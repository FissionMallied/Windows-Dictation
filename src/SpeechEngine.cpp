#include "SpeechEngine.h"
#include <filesystem>
#include <chrono>
#include <cmath>
#include <algorithm>
#include <cctype>
#include <regex>

namespace fs = std::filesystem;

namespace wd {

namespace {

void SilentWhisperLogCallback(enum ggml_log_level /*level*/, const char* /*text*/, void* /*user_data*/) {
    // Suppress noisy ggml console/stderr spam during GUI runtime
}

int GetOptimalCpuThreadCount() {
    unsigned int hw = std::thread::hardware_concurrency();
    if (hw == 0) return 4;
    // Physical core count (~half of logical hyperthreads, clamped between 4 and 12) performs best in ggml
    int physicalApprox = static_cast<int>((std::max)(4u, hw / 2));
    return std::clamp(physicalApprox, 4, 12);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string TrimAscii(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

} // namespace

SpeechEngine::WhisperApiTable SpeechEngine::WhisperApiTable::CreateNativeStatic() {
    WhisperApiTable t;
    t.isDynamicCuda = false;
    t.context_default_params = &::whisper_context_default_params;
    t.init_from_file_with_params = &::whisper_init_from_file_with_params;
    t.free_ctx = &::whisper_free;
    t.full_default_params = &::whisper_full_default_params;
    t.full = &::whisper_full;
    t.full_n_segments = &::whisper_full_n_segments;
    t.full_get_segment_text = &::whisper_full_get_segment_text;
    t.full_get_segment_no_speech_prob = &::whisper_full_get_segment_no_speech_prob;
    t.full_lang_id = &::whisper_full_lang_id;
    t.lang_str = &::whisper_lang_str;
    t.is_multilingual = &::whisper_is_multilingual;
    t.log_set = &::whisper_log_set;
    return t;
}

bool SpeechEngine::WhisperApiTable::TryLoadCudaPlugin(const std::wstring& cudaDir, WhisperApiTable& outApi) {
    static std::mutex s_cudaLoadMutex;
    static bool s_attempted = false;
    static bool s_loadedOk = false;
    static WhisperApiTable s_cachedApi;

    std::lock_guard<std::mutex> lk(s_cudaLoadMutex);
    if (s_attempted) {
        if (s_loadedOk) outApi = s_cachedApi;
        return s_loadedOk;
    }
    s_attempted = true;

    fs::path dir(cudaDir);
    fs::path whisperDll = dir / L"whisper.dll";
    fs::path ggmlDll = dir / L"ggml.dll";
    fs::path ggmlBaseDll = dir / L"ggml-base.dll";
    fs::path ggmlCudaDll = dir / L"ggml-cuda.dll";

    if (!fs::exists(whisperDll) || !fs::exists(ggmlDll) || !fs::exists(ggmlCudaDll)) {
        return false;
    }

    // Verify NVIDIA CUDA driver (nvcuda.dll) is present on the host OS
    HMODULE hNvCuda = LoadLibraryW(L"nvcuda.dll");
    if (!hNvCuda) {
        return false;
    }
    FreeLibrary(hNvCuda);

    // Temporarily add cudaDir to DLL search path so cudart64 / cublas64 / ggml-base resolve cleanly
    SetDllDirectoryW(dir.c_str());

    HMODULE hBase = LoadLibraryExW(ggmlBaseDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE hGgml = LoadLibraryExW(ggmlDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    HMODULE hWhisper = LoadLibraryExW(whisperDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);

    if (!hBase || !hGgml || !hWhisper) {
        SetDllDirectoryW(nullptr);
        return false;
    }

    using PFN_load_all_from_path = void (*)(const char*);
    using PFN_dev_by_type = ggml_backend_dev_t (*)(enum ggml_backend_dev_type);
    using PFN_dev_description = const char* (*)(ggml_backend_dev_t);

    auto fnLoadAll = reinterpret_cast<PFN_load_all_from_path>(GetProcAddress(hGgml, "ggml_backend_load_all_from_path"));
    auto fnDevByType = reinterpret_cast<PFN_dev_by_type>(GetProcAddress(hGgml, "ggml_backend_dev_by_type"));
    auto fnDevDesc = reinterpret_cast<PFN_dev_description>(GetProcAddress(hBase, "ggml_backend_dev_description"));

    if (!fnLoadAll || !fnDevByType) {
        SetDllDirectoryW(nullptr);
        return false;
    }

    const std::string dirUtf8 = SettingsManager::WideToUtf8(dir.wstring());
    fnLoadAll(dirUtf8.c_str());
    SetDllDirectoryW(nullptr);

    ggml_backend_dev_t gpuDev = fnDevByType(GGML_BACKEND_DEVICE_TYPE_GPU);
    if (!gpuDev) {
        return false;
    }

    WhisperApiTable t;
    t.isDynamicCuda = true;
    t.hGgmlBase = hBase;
    t.hGgml = hGgml;
    t.hWhisper = hWhisper;
    if (fnDevDesc) {
        const char* desc = fnDevDesc(gpuDev);
        if (desc && desc[0]) {
            t.gpuDeviceName = SettingsManager::Utf8ToWide(desc);
        }
    }
    if (t.gpuDeviceName.empty()) {
        t.gpuDeviceName = L"NVIDIA CUDA GPU";
    }

    t.context_default_params = reinterpret_cast<decltype(t.context_default_params)>(GetProcAddress(hWhisper, "whisper_context_default_params"));
    t.init_from_file_with_params = reinterpret_cast<decltype(t.init_from_file_with_params)>(GetProcAddress(hWhisper, "whisper_init_from_file_with_params"));
    t.free_ctx = reinterpret_cast<decltype(t.free_ctx)>(GetProcAddress(hWhisper, "whisper_free"));
    t.full_default_params = reinterpret_cast<decltype(t.full_default_params)>(GetProcAddress(hWhisper, "whisper_full_default_params"));
    t.full = reinterpret_cast<decltype(t.full)>(GetProcAddress(hWhisper, "whisper_full"));
    t.full_n_segments = reinterpret_cast<decltype(t.full_n_segments)>(GetProcAddress(hWhisper, "whisper_full_n_segments"));
    t.full_get_segment_text = reinterpret_cast<decltype(t.full_get_segment_text)>(GetProcAddress(hWhisper, "whisper_full_get_segment_text"));
    t.full_get_segment_no_speech_prob = reinterpret_cast<decltype(t.full_get_segment_no_speech_prob)>(GetProcAddress(hWhisper, "whisper_full_get_segment_no_speech_prob"));
    t.full_lang_id = reinterpret_cast<decltype(t.full_lang_id)>(GetProcAddress(hWhisper, "whisper_full_lang_id"));
    t.lang_str = reinterpret_cast<decltype(t.lang_str)>(GetProcAddress(hWhisper, "whisper_lang_str"));
    t.is_multilingual = reinterpret_cast<decltype(t.is_multilingual)>(GetProcAddress(hWhisper, "whisper_is_multilingual"));
    t.log_set = reinterpret_cast<decltype(t.log_set)>(GetProcAddress(hWhisper, "whisper_log_set"));

    if (!t.context_default_params || !t.init_from_file_with_params || !t.free_ctx ||
        !t.full_default_params || !t.full || !t.full_n_segments || !t.full_get_segment_text) {
        return false;
    }

    s_cachedApi = t;
    s_loadedOk = true;
    outApi = t;
    return true;
}

SpeechEngine::SpeechEngine() {
    m_api = WhisperApiTable::CreateNativeStatic();
    m_workerThread = std::thread(&SpeechEngine::WorkerLoop, this);
}

SpeechEngine::~SpeechEngine() {
    {
        std::lock_guard<std::mutex> lk(m_queueMutex);
        m_stopWorker = true;
    }
    m_queueCv.notify_all();
    if (m_workerThread.joinable()) {
        m_workerThread.join();
    }
    Shutdown();
}

void SpeechEngine::SetCallbacks(ResultCallback onResult, PartialCallback onPartial, StatusCallback onStatus) {
    m_onResult = std::move(onResult);
    m_onPartial = std::move(onPartial);
    m_onStatus = std::move(onStatus);
}

void SpeechEngine::Shutdown() {
    m_ready.store(false);
    {
        std::lock_guard<std::mutex> lk(m_engineMutex);
        if (m_ctx && m_api.free_ctx) {
            m_api.free_ctx(m_ctx);
            m_ctx = nullptr;
        }
    }
    {
        std::lock_guard<std::mutex> vlk(m_vadMutex);
        if (m_vadCtx) {
            ::whisper_vad_free(m_vadCtx);
            m_vadCtx = nullptr;
        }
    }
}

bool SpeechEngine::Initialize(const std::wstring& modelPath,
                              const std::wstring& vadModelPath,
                              BackendPreference backendPref,
                              std::wstring* outError) {
    // Drain pending inference jobs before swapping model context
    {
        std::lock_guard<std::mutex> qlk(m_queueMutex);
        m_jobQueue.clear();
    }

    std::lock_guard<std::mutex> lk(m_engineMutex);
    m_ready.store(false);

    if (m_ctx && m_api.free_ctx) {
        m_api.free_ctx(m_ctx);
        m_ctx = nullptr;
    }
    {
        std::lock_guard<std::mutex> vlk(m_vadMutex);
        if (m_vadCtx) {
            ::whisper_vad_free(m_vadCtx);
            m_vadCtx = nullptr;
        }
    }

    if (!fs::exists(modelPath)) {
        if (outError) *outError = L"Whisper model file not found: " + modelPath;
        return false;
    }

    ::whisper_log_set(&SilentWhisperLogCallback, nullptr);

    // Load Silero Neural VAD v6.2.0 using native static AVX2 engine (ultra-fast <0.08ms/frame)
    if (!vadModelPath.empty() && fs::exists(vadModelPath)) {
        std::lock_guard<std::mutex> vlk(m_vadMutex);
        whisper_vad_context_params vparams = ::whisper_vad_default_context_params();
        vparams.n_threads = 2;
        vparams.use_gpu = false;
        const std::string vadUtf8 = SettingsManager::WideToUtf8(vadModelPath);
        m_vadCtx = ::whisper_vad_init_from_file_with_params(vadUtf8.c_str(), vparams);
    }

    const std::string modelUtf8 = SettingsManager::WideToUtf8(modelPath);
    bool loadedOnGpu = false;

    if (backendPref == BackendPreference::AutoGpuPreferred) {
        WhisperApiTable cudaApi;
        if (WhisperApiTable::TryLoadCudaPlugin(SettingsManager::GetCudaPluginDir(), cudaApi)) {
            if (cudaApi.log_set) {
                cudaApi.log_set(&SilentWhisperLogCallback, nullptr);
            }
            whisper_context_params cparams = cudaApi.context_default_params();
            cparams.use_gpu = true;
            cparams.flash_attn = true;
            cparams.gpu_device = 0;

            whisper_context* gpuCtx = cudaApi.init_from_file_with_params(modelUtf8.c_str(), cparams);
            if (gpuCtx) {
                m_api = cudaApi;
                m_ctx = gpuCtx;
                loadedOnGpu = true;
                m_usingGpu.store(true);
                m_backendDesc = L"GPU (CUDA • " + cudaApi.gpuDeviceName + L")";
            }
        }
    }

    if (!loadedOnGpu) {
        m_api = WhisperApiTable::CreateNativeStatic();
        whisper_context_params cparams = m_api.context_default_params();
        cparams.use_gpu = false;
        cparams.flash_attn = true;

        m_ctx = m_api.init_from_file_with_params(modelUtf8.c_str(), cparams);
        if (!m_ctx) {
            if (outError) *outError = L"Failed to initialize Whisper model context.";
            return false;
        }
        m_usingGpu.store(false);
        m_backendDesc = L"CPU (Native AVX2 + OpenMP • " + std::to_wstring(GetOptimalCpuThreadCount()) + L" Threads)";
    }

    m_loadedModelName = fs::path(modelPath).filename().wstring();
    m_rollingPromptContext.clear();
    m_ready.store(true);
    return true;
}

std::wstring SpeechEngine::GetBackendDescription() const {
    std::lock_guard<std::mutex> lk(m_engineMutex);
    return m_backendDesc;
}

std::wstring SpeechEngine::GetLoadedModelName() const {
    std::lock_guard<std::mutex> lk(m_engineMutex);
    return m_loadedModelName;
}

void SpeechEngine::BeginDictationSession(const AppSettings& settings) {
    std::lock_guard<std::mutex> lk(m_streamMutex);
    m_sessionActive = true;
    ++m_sessionId;
    m_sessionSettings = settings;
    m_preRollBuffer.clear();
    m_vadFrameAccum.clear();
    m_currentUtterance.clear();
    m_uncommittedAudio.clear();
    m_inSpeechSegment = false;
    m_speechDurationMs = 0;
    m_silenceDurationMs = 0;
    m_samplesSinceLastPreview = 0;
    m_vadSpeechActive.store(false);

    {
        std::lock_guard<std::mutex> elk(m_engineMutex);
        m_rollingPromptContext.clear();
    }
    {
        std::lock_guard<std::mutex> vlk(m_vadMutex);
        if (m_vadCtx) {
            ::whisper_vad_reset_state(m_vadCtx);
        }
    }
}

void SpeechEngine::FeedAudio16k(const float* samples, size_t count, float /*rms*/) {
    if (!samples || count == 0 || !m_ready.load()) return;

    std::vector<InferenceJob> jobsToEnqueue;

    {
        std::lock_guard<std::mutex> lk(m_streamMutex);
        if (!m_sessionActive) return;

        for (size_t i = 0; i < count; ++i) {
            m_vadFrameAccum.push_back(samples[i]);
        }

        // Process 512-sample (32 ms @ 16000 Hz) Silero VAD frames
        constexpr size_t kVadFrameSamples = 512;
        constexpr int kFrameMs = 32;
        constexpr size_t kMaxPreRollSamples = 5760; // 360 ms pre-speech ring buffer
        constexpr size_t kMaxUtteranceSamples = 16000 * 26; // Force commit at 26s before Whisper 30s window
        constexpr size_t kMaxUncommittedFallback = 16000 * 22;

        while (m_vadFrameAccum.size() >= kVadFrameSamples) {
            float frame[kVadFrameSamples];
            std::copy_n(m_vadFrameAccum.begin(), kVadFrameSamples, frame);
            m_vadFrameAccum.erase(m_vadFrameAccum.begin(), m_vadFrameAccum.begin() + kVadFrameSamples);

            // Track rolling fallback audio since last committed utterance so manual Stop/Push-to-Talk never drops quiet speech
            if (m_uncommittedAudio.size() + kVadFrameSamples > kMaxUncommittedFallback) {
                const size_t drop = (m_uncommittedAudio.size() + kVadFrameSamples) - kMaxUncommittedFallback;
                m_uncommittedAudio.erase(m_uncommittedAudio.begin(),
                                         m_uncommittedAudio.begin() + (std::min)(drop, m_uncommittedAudio.size()));
            }
            m_uncommittedAudio.insert(m_uncommittedAudio.end(), frame, frame + kVadFrameSamples);

            // Compute frame RMS energy
            float sq = 0.0f;
            for (size_t i = 0; i < kVadFrameSamples; ++i) sq += frame[i] * frame[i];
            const float frameRms = std::sqrt(sq / static_cast<float>(kVadFrameSamples));

            // Neural Silero VAD check using dedicated m_vadMutex (never blocked by Whisper inference!)
            bool isSpeech = false;
            {
                std::lock_guard<std::mutex> vlk(m_vadMutex);
                if (m_vadCtx) {
                    if (frameRms > 0.00015f) {
                        // Gentle 3x VAD pre-gain for quiet unboosted laptop microphones
                        float vadInput[kVadFrameSamples];
                        const float vadGain = (frameRms < 0.022f) ? 3.2f : 1.0f;
                        for (size_t i = 0; i < kVadFrameSamples; ++i) {
                            vadInput[i] = std::clamp(frame[i] * vadGain, -1.0f, 1.0f);
                        }
                        ::whisper_vad_detect_speech_no_reset(m_vadCtx, vadInput, static_cast<int>(kVadFrameSamples));
                        const int nProbs = ::whisper_vad_n_probs(m_vadCtx);
                        const float* probs = ::whisper_vad_probs(m_vadCtx);
                        if (nProbs > 0 && probs) {
                            const float prob = probs[nProbs - 1];
                            isSpeech = (prob >= (m_inSpeechSegment ? 0.26f : 0.40f));
                        }
                    } else {
                        // Still advance LSTM state on quiet frames so hangover decays naturally
                        ::whisper_vad_detect_speech_no_reset(m_vadCtx, frame, static_cast<int>(kVadFrameSamples));
                    }
                } else {
                    isSpeech = (frameRms >= (m_inSpeechSegment ? 0.0045f : 0.0085f));
                }
            }

            m_vadSpeechActive.store(isSpeech);

            if (!m_inSpeechSegment) {
                // Maintain rolling 360ms pre-speech buffer so initial consonants are never clipped
                for (size_t i = 0; i < kVadFrameSamples; ++i) {
                    if (m_preRollBuffer.size() >= kMaxPreRollSamples) {
                        m_preRollBuffer.pop_front();
                    }
                    m_preRollBuffer.push_back(frame[i]);
                }

                if (isSpeech) {
                    m_inSpeechSegment = true;
                    m_speechDurationMs = kFrameMs;
                    m_silenceDurationMs = 0;
                    m_samplesSinceLastPreview = 0;
                    m_currentUtterance.assign(m_preRollBuffer.begin(), m_preRollBuffer.end());
                    m_preRollBuffer.clear();
                }
            } else {
                m_currentUtterance.insert(m_currentUtterance.end(), frame, frame + kVadFrameSamples);
                m_samplesSinceLastPreview += kVadFrameSamples;

                if (isSpeech) {
                    m_speechDurationMs += kFrameMs;
                    m_silenceDurationMs = 0;
                } else {
                    m_silenceDurationMs += kFrameMs;
                }

                // Live partial HUD preview on GPU every ~1.4s of active speech
                if (m_usingGpu.load() &&
                    m_speechDurationMs >= 800 &&
                    m_samplesSinceLastPreview >= 16000 * 14 / 10 &&
                    m_currentUtterance.size() <= 16000 * 24) {
                    m_samplesSinceLastPreview = 0;
                    InferenceJob previewJob;
                    previewJob.pcm16k = m_currentUtterance;
                    previewJob.settings = m_sessionSettings;
                    previewJob.isPartialPreview = true;
                    previewJob.sessionId = m_sessionId;
                    jobsToEnqueue.push_back(std::move(previewJob));
                }

                // Commit utterance automatically on natural pause (if enabled) or max 26s window
                const bool hitNaturalPause = m_sessionSettings.autoCommitOnPause &&
                                             (m_silenceDurationMs >= m_sessionSettings.pauseDurationMs);
                const bool hitMaxWindow = (m_currentUtterance.size() >= kMaxUtteranceSamples);

                if (hitNaturalPause || hitMaxWindow) {
                    if (m_speechDurationMs >= 160 && m_currentUtterance.size() >= 3200) {
                        InferenceJob commitJob;
                        commitJob.pcm16k = std::move(m_currentUtterance);
                        commitJob.settings = m_sessionSettings;
                        commitJob.isPartialPreview = false;
                        commitJob.sessionId = m_sessionId;
                        jobsToEnqueue.push_back(std::move(commitJob));
                        m_uncommittedAudio.clear();
                    }
                    m_currentUtterance.clear();
                    m_inSpeechSegment = false;
                    m_speechDurationMs = 0;
                    m_silenceDurationMs = 0;
                    m_samplesSinceLastPreview = 0;
                }
            }
        }
    }

    if (!jobsToEnqueue.empty()) {
        std::lock_guard<std::mutex> qlk(m_queueMutex);
        for (auto& job : jobsToEnqueue) {
            if (job.isPartialPreview) {
                // Drop any older queued partial preview so preview never lags behind real-time
                m_jobQueue.erase(
                    std::remove_if(m_jobQueue.begin(), m_jobQueue.end(),
                                   [](const InferenceJob& j) { return j.isPartialPreview; }),
                    m_jobQueue.end());
            }
            m_jobQueue.push_back(std::move(job));
        }
        m_queueCv.notify_one();
    }
}

void SpeechEngine::EndDictationSession(bool commitRemainingAudio) {
    InferenceJob finalJob;
    bool hasFinalJob = false;

    {
        std::lock_guard<std::mutex> lk(m_streamMutex);
        if (!m_sessionActive) return;
        m_sessionActive = false;
        m_vadSpeechActive.store(false);

        if (commitRemainingAudio) {
            if (!m_vadFrameAccum.empty()) {
                if (m_inSpeechSegment) {
                    m_currentUtterance.insert(m_currentUtterance.end(), m_vadFrameAccum.begin(), m_vadFrameAccum.end());
                }
                m_uncommittedAudio.insert(m_uncommittedAudio.end(), m_vadFrameAccum.begin(), m_vadFrameAccum.end());
            }

            if (m_inSpeechSegment && m_speechDurationMs >= 120 && m_currentUtterance.size() >= 2400) {
                // Pad 200ms of clean trailing silence so Whisper cleanly terminates the final word
                m_currentUtterance.insert(m_currentUtterance.end(), 3200, 0.0f);
                finalJob.pcm16k = std::move(m_currentUtterance);
                finalJob.settings = m_sessionSettings;
                finalJob.isPartialPreview = false;
                finalJob.sessionId = m_sessionId;
                hasFinalJob = true;
            } else if (m_uncommittedAudio.size() >= 3600) {
                // Fallback for quick Push-to-Talk or quiet speech below VAD threshold: check if non-zero signal exists
                float peak = 0.0f;
                for (float s : m_uncommittedAudio) peak = (std::max)(peak, std::abs(s));
                if (peak > 0.0012f) {
                    m_uncommittedAudio.insert(m_uncommittedAudio.end(), 3200, 0.0f);
                    finalJob.pcm16k = std::move(m_uncommittedAudio);
                    finalJob.settings = m_sessionSettings;
                    finalJob.isPartialPreview = false;
                    finalJob.sessionId = m_sessionId;
                    hasFinalJob = true;
                }
            }
        } else {
            ++m_sessionId; // Invalidate any queued jobs from cancelled session
        }

        m_preRollBuffer.clear();
        m_vadFrameAccum.clear();
        m_currentUtterance.clear();
        m_uncommittedAudio.clear();
        m_inSpeechSegment = false;
    }

    {
        std::lock_guard<std::mutex> qlk(m_queueMutex);
        if (!commitRemainingAudio) {
            m_jobQueue.clear();
        } else {
            // Remove stale partial previews when committing final utterance
            m_jobQueue.erase(
                std::remove_if(m_jobQueue.begin(), m_jobQueue.end(),
                               [](const InferenceJob& j) { return j.isPartialPreview; }),
                m_jobQueue.end());
            if (hasFinalJob) {
                m_jobQueue.push_back(std::move(finalJob));
            }
        }
    }
    m_queueCv.notify_one();
}

void SpeechEngine::WorkerLoop() {
    while (true) {
        InferenceJob job;
        {
            std::unique_lock<std::mutex> qlk(m_queueMutex);
            m_queueCv.wait(qlk, [this]() { return m_stopWorker || !m_jobQueue.empty(); });
            if (m_stopWorker) break;
            job = std::move(m_jobQueue.front());
            m_jobQueue.pop_front();
        }

        if (job.isPartialPreview) {
            // Skip partial preview if a final commit job is already waiting right behind it
            std::lock_guard<std::mutex> qlk(m_queueMutex);
            if (!m_jobQueue.empty()) continue;
        }

        m_transcribingCount.fetch_add(1);
        TranscriptionResult res;
        {
            std::lock_guard<std::mutex> elk(m_engineMutex);
            res = RunWhisperInferenceLocked(
                job.pcm16k,
                job.settings.language,
                job.settings.translateToEnglish,
                job.settings.voiceCommands,
                job.isPartialPreview);
        }
        m_transcribingCount.fetch_sub(1);

        if (job.isPartialPreview) {
            if (!res.text.empty() && m_onPartial) {
                m_onPartial(res.text);
            }
        } else {
            if ((!res.text.empty() || res.command != VoiceCommandType::None) && m_onResult) {
                m_onResult(res);
            }
        }
    }
}

TranscriptionResult SpeechEngine::TranscribeBufferSync(const std::vector<float>& samples16k,
                                                       const std::string& language,
                                                       bool translateToEnglish,
                                                       bool enableVoiceCommands) {
    std::lock_guard<std::mutex> elk(m_engineMutex);
    return RunWhisperInferenceLocked(samples16k, language, translateToEnglish, enableVoiceCommands, false);
}

TranscriptionResult SpeechEngine::RunWhisperInferenceLocked(const std::vector<float>& pcm16k,
                                                            const std::string& language,
                                                            bool translateToEnglish,
                                                            bool enableVoiceCommands,
                                                            bool isPartial) {
    TranscriptionResult out;
    out.isFinalUtterance = !isPartial;
    out.usedGpu = m_usingGpu.load();

    if (!m_ctx || pcm16k.empty()) {
        return out;
    }

    // Whisper expects at least ~1.05s of audio samples for stable STFT mel padding
    std::vector<float> padded;
    const float* audioPtr = pcm16k.data();
    int audioLen = static_cast<int>(pcm16k.size());
    if (audioLen < 16800) {
        padded = pcm16k;
        padded.resize(16800, 0.0f);
        audioPtr = padded.data();
        audioLen = static_cast<int>(padded.size());
    }

    out.audioDurationSec = static_cast<double>(pcm16k.size()) / 16000.0;

    // Gentle peak normalization if microphone gain was quiet (peak between 0.0015 and 0.40)
    float peak = 0.0f;
    for (float s : pcm16k) peak = (std::max)(peak, std::abs(s));
    if (peak > 0.0015f && peak < 0.40f) {
        if (padded.empty()) padded = pcm16k;
        if (padded.size() < 16800) padded.resize(16800, 0.0f);
        const float gain = (std::min)(14.0f, 0.68f / peak);
        for (float& s : padded) s = std::clamp(s * gain, -1.0f, 1.0f);
        audioPtr = padded.data();
        audioLen = static_cast<int>(padded.size());
    }

    whisper_full_params wparams = m_api.full_default_params(WHISPER_SAMPLING_GREEDY);
    wparams.n_threads = GetOptimalCpuThreadCount();
    wparams.print_progress = false;
    wparams.print_realtime = false;
    wparams.print_special = false;
    wparams.print_timestamps = false;
    wparams.no_timestamps = true;
    wparams.single_segment = isPartial;
    wparams.suppress_blank = true;
    wparams.suppress_nst = true;
    wparams.temperature = 0.0f;
    wparams.temperature_inc = isPartial ? 0.0f : 0.2f;
    wparams.greedy.best_of = 1;
    wparams.no_speech_thold = 0.6f;
    wparams.logprob_thold = -1.0f;
    wparams.entropy_thold = 2.4f;
    wparams.translate = translateToEnglish;
    wparams.no_context = true;

    // Carry rolling sentence context for seamless multi-sentence capitalization & terminology
    if (!isPartial && !m_rollingPromptContext.empty()) {
        wparams.initial_prompt = m_rollingPromptContext.c_str();
    }

    const bool modelMultilingual = m_api.is_multilingual ? (m_api.is_multilingual(m_ctx) != 0) : true;
    std::string effectiveLang = language;
    if (!modelMultilingual) {
        effectiveLang = "en";
    }
    if (effectiveLang.empty() || effectiveLang == "auto") {
        wparams.language = "auto";
        wparams.detect_language = false;
    } else {
        wparams.language = effectiveLang.c_str();
    }

    // On CPU, dynamically scale audio_ctx for short clips (< 14s) to cut encoder latency up to 2.5x!
    // On CUDA GPU, full 1500 context already executes in ~100ms with maximum positional fidelity.
    if (!m_usingGpu.load() && audioLen < 16000 * 14) {
        int neededCtx = ((audioLen / 320) + 128 + 63) & ~63;
        wparams.audio_ctx = std::clamp(neededCtx, 512, 1500);
    }

    const auto t0 = std::chrono::steady_clock::now();
    const int rc = m_api.full(m_ctx, wparams, audioPtr, audioLen);
    const auto t1 = std::chrono::steady_clock::now();
    out.inferenceMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    if (rc != 0) {
        return out;
    }

    if (m_api.full_lang_id && m_api.lang_str) {
        const int langId = m_api.full_lang_id(m_ctx);
        const char* lstr = m_api.lang_str(langId);
        if (lstr) out.detectedLang = lstr;
    }

    const int nSeg = m_api.full_n_segments(m_ctx);
    std::string combined;
    float noSpeechSum = 0.0f;
    int validSegs = 0;

    for (int i = 0; i < nSeg; ++i) {
        float nsp = m_api.full_get_segment_no_speech_prob
            ? m_api.full_get_segment_no_speech_prob(m_ctx, i)
            : 0.0f;
        const char* segText = m_api.full_get_segment_text(m_ctx, i);
        if (!segText) continue;

        if (nsp > 0.82f) continue; // Filter high no-speech probability silence segments
        combined += segText;
        noSpeechSum += nsp;
        ++validSegs;
    }

    const float avgNoSpeech = (validSegs > 0) ? (noSpeechSum / static_cast<float>(validSegs)) : 1.0f;
    VoiceCommandType cmd = VoiceCommandType::None;
    std::string cleaned = CleanAndFilterTranscript(
        combined,
        out.audioDurationSec,
        avgNoSpeech,
        enableVoiceCommands && !isPartial,
        cmd);

    out.command = cmd;
    out.text = SettingsManager::Utf8ToWide(cleaned);

    if (!isPartial && !cleaned.empty() && cmd == VoiceCommandType::None) {
        if (!m_rollingPromptContext.empty()) m_rollingPromptContext += " ";
        m_rollingPromptContext += cleaned;
        if (m_rollingPromptContext.size() > 260) {
            m_rollingPromptContext = m_rollingPromptContext.substr(m_rollingPromptContext.size() - 260);
        }
    }

    return out;
}

std::string SpeechEngine::CleanAndFilterTranscript(const std::string& rawText,
                                                   double durationSec,
                                                   float avgNoSpeechProb,
                                                   bool enableVoiceCommands,
                                                   VoiceCommandType& outCmd) {
    outCmd = VoiceCommandType::None;
    if (rawText.empty()) return "";

    // Strip bracketed/parenthesized non-speech tags like [BLANK_AUDIO], [Music], (typing), *sigh*
    std::string s = rawText;
    static const std::regex kArtifactRegex(R"((\[[^\]]*\]|\([^\)]*\)|\*[^\*]*\*))");
    s = std::regex_replace(s, kArtifactRegex, " ");

    // Collapse multiple spaces
    std::string collapsed;
    collapsed.reserve(s.size());
    bool prevSpace = false;
    for (char c : s) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (!prevSpace) {
                collapsed.push_back(' ');
                prevSpace = true;
            }
        } else {
            collapsed.push_back(c);
            prevSpace = false;
        }
    }
    s = TrimAscii(collapsed);
    if (s.empty()) return "";

    // Filter classic Whisper silence hallucinations on very short/high-no_speech clips
    std::string lower = ToLowerAscii(s);
    while (!lower.empty() && std::ispunct(static_cast<unsigned char>(lower.back()))) {
        lower.pop_back();
    }
    lower = TrimAscii(lower);

    if ((avgNoSpeechProb > 0.52f || durationSec < 0.55) &&
        (lower == "thank you" || lower == "thanks for watching" ||
         lower == "thank you for watching" || lower == "you" ||
         lower == "bye" || lower == "subtitles by the amara.org community")) {
        return "";
    }

    if (enableVoiceCommands) {
        if (lower == "scratch that" || lower == "delete that" || lower == "undo that") {
            outCmd = VoiceCommandType::ScratchLastUtterance;
            return "";
        }
        if (lower == "new line" || lower == "next line") {
            return "\n";
        }
        if (lower == "new paragraph" || lower == "next paragraph") {
            return "\n\n";
        }

        // Inline voice commands inside dictated sentences ("Hello world new line how are you")
        static const std::regex kNewParaInline(R"(\s*\bnew paragraph\b[\.,!\?]?\s*)", std::regex_constants::icase);
        static const std::regex kNewLineInline(R"(\s*\bnew line\b[\.,!\?]?\s*)", std::regex_constants::icase);
        s = std::regex_replace(s, kNewParaInline, "\n\n");
        s = std::regex_replace(s, kNewLineInline, "\n");
    }

    return s;
}

} // namespace wd
