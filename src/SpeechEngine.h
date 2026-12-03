#pragma once

#include "Settings.h"
#include "whisper.h"
#include "ggml-backend.h"

#include <windows.h>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <functional>

namespace wd {

enum class VoiceCommandType {
    None = 0,
    ScratchLastUtterance
};

struct TranscriptionResult {
    std::wstring text;            // Final formatted UTF-16 text ready to inject
    std::string detectedLang;     // e.g. "en", "hi", "es"
    double audioDurationSec = 0.0;
    double inferenceMs = 0.0;
    bool usedGpu = false;
    bool isFinalUtterance = true;
    VoiceCommandType command = VoiceCommandType::None;
};

class SpeechEngine {
public:
    using ResultCallback = std::function<void(const TranscriptionResult&)>;
    using PartialCallback = std::function<void(const std::wstring&)>;
    using StatusCallback = std::function<void(const std::wstring&)>;

    SpeechEngine();
    ~SpeechEngine();

    // Initializes (or reloads) the Whisper speech model + Silero Neural VAD model.
    bool Initialize(const std::wstring& modelPath,
                    const std::wstring& vadModelPath,
                    BackendPreference backendPref,
                    std::wstring* outError = nullptr);

    void Shutdown();

    bool IsReady() const { return m_ready.load(); }
    bool IsUsingGpu() const { return m_usingGpu.load(); }
    bool IsTranscribing() const { return m_transcribingCount.load() > 0; }
    bool IsSpeechDetected() const { return m_vadSpeechActive.load(); }

    std::wstring GetBackendDescription() const;
    std::wstring GetLoadedModelName() const;

    void SetCallbacks(ResultCallback onResult, PartialCallback onPartial, StatusCallback onStatus);

    // Live Dictation Session Control
    void BeginDictationSession(const AppSettings& settings);
    void FeedAudio16k(const float* samples, size_t count, float rms);
    void EndDictationSession(bool commitRemainingAudio);

    // Standalone one-shot transcription (for WAV file transcription and --self-test benchmark)
    TranscriptionResult TranscribeBufferSync(const std::vector<float>& samples16k,
                                             const std::string& language,
                                             bool translateToEnglish = false,
                                             bool enableVoiceCommands = false);

private:
    struct WhisperApiTable {
        bool isDynamicCuda = false;
        HMODULE hGgmlBase = nullptr;
        HMODULE hGgml = nullptr;
        HMODULE hWhisper = nullptr;
        std::wstring gpuDeviceName;

        decltype(&::whisper_context_default_params) context_default_params = nullptr;
        decltype(&::whisper_init_from_file_with_params) init_from_file_with_params = nullptr;
        decltype(&::whisper_free) free_ctx = nullptr;
        decltype(&::whisper_full_default_params) full_default_params = nullptr;
        decltype(&::whisper_full) full = nullptr;
        decltype(&::whisper_full_n_segments) full_n_segments = nullptr;
        decltype(&::whisper_full_get_segment_text) full_get_segment_text = nullptr;
        decltype(&::whisper_full_get_segment_no_speech_prob) full_get_segment_no_speech_prob = nullptr;
        decltype(&::whisper_full_lang_id) full_lang_id = nullptr;
        decltype(&::whisper_lang_str) lang_str = nullptr;
        decltype(&::whisper_is_multilingual) is_multilingual = nullptr;
        decltype(&::whisper_log_set) log_set = nullptr;

        static WhisperApiTable CreateNativeStatic();
        static bool TryLoadCudaPlugin(const std::wstring& cudaDir, WhisperApiTable& outApi);
    };

    struct InferenceJob {
        std::vector<float> pcm16k;
        AppSettings settings;
        bool isPartialPreview = false;
        uint64_t sessionId = 0;
    };

    void WorkerLoop();
    TranscriptionResult RunWhisperInferenceLocked(const std::vector<float>& pcm16k,
                                                  const std::string& language,
                                                  bool translateToEnglish,
                                                  bool enableVoiceCommands,
                                                  bool isPartial);
    static std::string CleanAndFilterTranscript(const std::string& rawText,
                                                double durationSec,
                                                float avgNoSpeechProb,
                                                bool enableVoiceCommands,
                                                VoiceCommandType& outCmd);

    WhisperApiTable m_api;
    whisper_context* m_ctx = nullptr;
    whisper_vad_context* m_vadCtx = nullptr; // Uses native static Silero VAD (<0.08ms/frame on CPU)

    mutable std::mutex m_engineMutex;
    mutable std::mutex m_vadMutex; // Separate lock so live VAD never blocks during Whisper inference
    std::wstring m_backendDesc = L"Uninitialized";
    std::wstring m_loadedModelName;
    std::string m_rollingPromptContext;

    std::atomic<bool> m_ready{false};
    std::atomic<bool> m_usingGpu{false};
    std::atomic<int> m_transcribingCount{0};
    std::atomic<bool> m_vadSpeechActive{false};

    // Streaming audio & VAD segmentation state
    std::mutex m_streamMutex;
    bool m_sessionActive = false;
    uint64_t m_sessionId = 0;
    AppSettings m_sessionSettings;
    std::deque<float> m_preRollBuffer;       // 360ms pre-speech ring buffer (5760 samples)
    std::vector<float> m_vadFrameAccum;      // Accumulates 512-sample (32ms) frames for Silero VAD
    std::vector<float> m_currentUtterance;   // Active speech utterance buffer
    std::vector<float> m_uncommittedAudio;   // Rolling fallback audio since last commit for short/quiet manual stops
    bool m_inSpeechSegment = false;
    int m_speechDurationMs = 0;
    int m_silenceDurationMs = 0;
    size_t m_samplesSinceLastPreview = 0;

    // Async inference worker queue
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<InferenceJob> m_jobQueue;
    bool m_stopWorker = false;
    std::thread m_workerThread;

    ResultCallback m_onResult;
    PartialCallback m_onPartial;
    StatusCallback m_onStatus;
};

} // namespace wd
