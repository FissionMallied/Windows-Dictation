#include "AudioCapture.h"
#include "WavUtils.h"

#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>
#include <ksmedia.h>
#include <cmath>
#include <cwctype>
#include <algorithm>
#include <future>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

namespace wd {

namespace {

struct ComInitGuard {
    HRESULT hr;
    ComInitGuard() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComInitGuard() {
        if (SUCCEEDED(hr)) CoUninitialize();
    }
};

template <typename T>
struct ComPtrSimple {
    T* ptr = nullptr;
    ~ComPtrSimple() { Reset(); }
    void Reset() {
        if (ptr) {
            ptr->Release();
            ptr = nullptr;
        }
    }
    T** operator&() { return &ptr; }
    T* operator->() const { return ptr; }
    explicit operator bool() const { return ptr != nullptr; }
};

std::wstring ToLowerWide(std::wstring s) {
    for (wchar_t& c : s) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return s;
}

bool IsVirtualOrLoopbackMicName(const std::wstring& friendlyName) {
    const std::wstring low = ToLowerWide(friendlyName);
    return (low.find(L"steam streaming") != std::wstring::npos) ||
           (low.find(L"stereo mix") != std::wstring::npos) ||
           (low.find(L"what u hear") != std::wstring::npos) ||
           (low.find(L"cable output") != std::wstring::npos) ||
           (low.find(L"vb-audio") != std::wstring::npos) ||
           (low.find(L"virtual audio") != std::wstring::npos);
}

std::wstring GetDeviceFriendlyName(IMMDevice* device) {
    if (!device) return L"Unknown Microphone";
    ComPtrSimple<IPropertyStore> props;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &props))) {
        return L"Microphone";
    }
    PROPVARIANT varName;
    PropVariantInit(&varName);
    std::wstring result = L"Microphone";
    if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &varName)) && varName.vt == VT_LPWSTR && varName.pwszVal) {
        result = varName.pwszVal;
    }
    PropVariantClear(&varName);
    return result;
}

void QueryEndpointMuteAndVolume(IMMDevice* device, bool& outMuted, int& outVolumePct) {
    outMuted = false;
    outVolumePct = 100;
    if (!device) return;

    ComPtrSimple<IAudioEndpointVolume> epVol;
    if (SUCCEEDED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(&epVol))) && epVol) {
        BOOL muted = FALSE;
        if (SUCCEEDED(epVol->GetMute(&muted))) {
            outMuted = (muted != FALSE);
        }
        float scalar = 1.0f;
        if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&scalar))) {
            outVolumePct = std::clamp(static_cast<int>(std::round(scalar * 100.0f)), 0, 100);
        }
    }
}

bool IsRegistryConsentDenied(HKEY rootKey, const wchar_t* subKey) {
    wchar_t val[64] = {};
    DWORD cb = sizeof(val);
    if (RegGetValueW(rootKey, subKey, L"Value", RRF_RT_REG_SZ, nullptr, val, &cb) == ERROR_SUCCESS) {
        if (_wcsicmp(val, L"Deny") == 0) {
            return true;
        }
    }
    return false;
}

// Selects the best default capture endpoint: prefers Windows Default (eConsole -> eMultimedia -> eCommunications),
// and if that default endpoint is muted or virtual while an unmuted physical microphone exists, falls back cleanly.
bool ResolveSmartDefaultDevice(IMMDeviceEnumerator* enumerator,
                               ComPtrSimple<IMMDevice>& outDevice,
                               bool& outWasFallbackFromMuted) {
    outWasFallbackFromMuted = false;
    if (!enumerator) return false;

    ComPtrSimple<IMMDevice> defDev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &defDev))) {
        if (FAILED(enumerator->GetDefaultAudioEndpoint(eCapture, eMultimedia, &defDev))) {
            enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &defDev);
        }
    }

    bool defMuted = false;
    int defVol = 100;
    std::wstring defName;
    if (defDev) {
        defName = GetDeviceFriendlyName(defDev.ptr);
        QueryEndpointMuteAndVolume(defDev.ptr, defMuted, defVol);
        if (!defMuted && defVol > 1 && !IsVirtualOrLoopbackMicName(defName)) {
            outDevice.ptr = defDev.ptr;
            defDev.ptr = nullptr;
            return true;
        }
    }

    // Default endpoint is muted, at 0% volume, or virtual — search active endpoints for an unmuted physical mic
    ComPtrSimple<IMMDeviceCollection> col;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT count = 0;
        col->GetCount(&count);
        for (int pass = 0; pass < 2; ++pass) {
            for (UINT i = 0; i < count; ++i) {
                ComPtrSimple<IMMDevice> candidate;
                if (FAILED(col->Item(i, &candidate)) || !candidate) continue;
                bool cMuted = false;
                int cVol = 100;
                QueryEndpointMuteAndVolume(candidate.ptr, cMuted, cVol);
                const std::wstring cName = GetDeviceFriendlyName(candidate.ptr);
                const bool cVirtual = IsVirtualOrLoopbackMicName(cName);

                // Pass 0: unmuted physical hardware microphone; Pass 1: any unmuted microphone
                if (!cMuted && cVol > 1 && (pass == 1 || !cVirtual)) {
                    outDevice.ptr = candidate.ptr;
                    candidate.ptr = nullptr;
                    outWasFallbackFromMuted = (defDev.ptr != nullptr);
                    return true;
                }
            }
        }
    }

    if (defDev) {
        outDevice.ptr = defDev.ptr;
        defDev.ptr = nullptr;
        return true;
    }
    return false;
}

} // namespace

AudioCapture::AudioCapture() {
    m_visualBars.fill(0.04f);
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
}

AudioCapture::~AudioCapture() {
    Stop();
    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
}

MicPrivacyState AudioCapture::CheckWindowsMicrophonePrivacy() {
    constexpr const wchar_t* kMicBase =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone";
    constexpr const wchar_t* kMicDesktop =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\CapabilityAccessManager\\ConsentStore\\microphone\\NonPackaged";

    if (IsRegistryConsentDenied(HKEY_LOCAL_MACHINE, kMicBase) ||
        IsRegistryConsentDenied(HKEY_CURRENT_USER, kMicBase)) {
        return MicPrivacyState::BlockedGlobalOrUser;
    }
    if (IsRegistryConsentDenied(HKEY_LOCAL_MACHINE, kMicDesktop) ||
        IsRegistryConsentDenied(HKEY_CURRENT_USER, kMicDesktop)) {
        return MicPrivacyState::BlockedDesktopApps;
    }
    return MicPrivacyState::Allowed;
}

std::vector<AudioDeviceInfo> AudioCapture::EnumerateMicrophones() {
    ComInitGuard com;
    std::vector<AudioDeviceInfo> list;

    ComPtrSimple<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        list.push_back({L"", L"System Default Microphone", true, false, 100, false});
        return list;
    }

    std::wstring osDefaultId;
    {
        ComPtrSimple<IMMDevice> osDef;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eConsole, &osDef)) ||
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eMultimedia, &osDef)) ||
            SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, eCommunications, &osDef))) {
            LPWSTR idStr = nullptr;
            if (SUCCEEDED(osDef->GetId(&idStr)) && idStr) {
                osDefaultId = idStr;
                CoTaskMemFree(idStr);
            }
        }
    }

    ComPtrSimple<IMMDevice> smartDef;
    bool usedFallback = false;
    bool smartMuted = false;
    int smartVol = 100;
    std::wstring smartLabel = L"System Default Microphone";
    if (ResolveSmartDefaultDevice(enumerator.ptr, smartDef, usedFallback) && smartDef) {
        const std::wstring chosenName = GetDeviceFriendlyName(smartDef.ptr);
        QueryEndpointMuteAndVolume(smartDef.ptr, smartMuted, smartVol);
        if (usedFallback) {
            smartLabel = L"Auto (" + chosenName + L" — default mic muted)";
        } else {
            smartLabel = L"System Default (" + chosenName + (smartMuted ? L" [MUTED])" : L")");
        }
    }
    list.push_back({L"", smartLabel, true, smartMuted, smartVol, false});

    ComPtrSimple<IMMDeviceCollection> collection;
    if (SUCCEEDED(enumerator->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &collection)) && collection) {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            ComPtrSimple<IMMDevice> dev;
            if (SUCCEEDED(collection->Item(i, &dev)) && dev) {
                LPWSTR idStr = nullptr;
                if (SUCCEEDED(dev->GetId(&idStr)) && idStr) {
                    std::wstring id(idStr);
                    CoTaskMemFree(idStr);

                    std::wstring rawName = GetDeviceFriendlyName(dev.ptr);
                    bool muted = false;
                    int volPct = 100;
                    QueryEndpointMuteAndVolume(dev.ptr, muted, volPct);
                    const bool virt = IsVirtualOrLoopbackMicName(rawName);

                    std::wstring display = rawName;
                    if (muted) {
                        display += L"  [MUTED]";
                    } else if (volPct <= 5) {
                        display += L"  [Low Vol " + std::to_wstring(volPct) + L"%]";
                    }

                    list.push_back({id, display, id == osDefaultId, muted, volPct, virt});
                }
            }
        }
    }
    return list;
}

bool AudioCapture::UnmuteMicrophoneEndpoint(const std::wstring& deviceId) {
    ComInitGuard com;
    ComPtrSimple<IMMDeviceEnumerator> enumerator;
    HRESULT hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) return false;

    auto unmuteDev = [](IMMDevice* dev) -> bool {
        if (!dev) return false;
        ComPtrSimple<IAudioEndpointVolume> epVol;
        if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                 reinterpret_cast<void**>(&epVol))) || !epVol) {
            return false;
        }
        HRESULT hrMute = epVol->SetMute(FALSE, nullptr);
        float scalar = 1.0f;
        if (SUCCEEDED(epVol->GetMasterVolumeLevelScalar(&scalar)) && scalar < 0.25f) {
            epVol->SetMasterVolumeLevelScalar(0.85f, nullptr);
        }
        return SUCCEEDED(hrMute);
    };

    if (!deviceId.empty()) {
        ComPtrSimple<IMMDevice> dev;
        if (SUCCEEDED(enumerator->GetDevice(deviceId.c_str(), &dev)) && dev) {
            return unmuteDev(dev.ptr);
        }
        return false;
    }

    // If System Default is selected, unmute the OS default capture device(s)
    bool anyOk = false;
    for (ERole role : {eConsole, eCommunications, eMultimedia}) {
        ComPtrSimple<IMMDevice> defDev;
        if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eCapture, role, &defDev)) && defDev) {
            if (unmuteDev(defDev.ptr)) anyOk = true;
        }
    }
    return anyOk;
}

bool AudioCapture::IsReceivingZeroSignal() const {
    if (!m_capturing.load()) return false;
    // After >= 900 ms of 16 kHz audio (14,400 samples), real hardware mics always have >= 0.00001 thermal noise
    if (m_capturedSamplesTotal.load() < 14400) return false;
    return m_peakSignalSeen.load() < 0.000005f;
}

bool AudioCapture::Start(const std::wstring& deviceId, AudioChunkCallback onAudioChunk, std::wstring* outError) {
    Stop();

    m_callback = std::move(onAudioChunk);
    m_stopRequested.store(false);
    m_activeEndpointMuted.store(false);
    m_peakSignalSeen.store(0.0f);
    m_capturedSamplesTotal.store(0);
    if (m_stopEvent) ResetEvent(m_stopEvent);

    std::promise<bool> readyPromise;
    std::future<bool> readyFuture = readyPromise.get_future();
    std::wstring initError;

    m_thread = std::thread([this, deviceId, &readyPromise, &initError]() {
        ComInitGuard com;
        ComPtrSimple<IMMDeviceEnumerator> enumerator;
        HRESULT hr = CoCreateInstance(
            __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&enumerator));
        if (FAILED(hr) || !enumerator) {
            initError = L"Failed to initialize WASAPI device enumerator.";
            readyPromise.set_value(false);
            return;
        }

        ComPtrSimple<IMMDevice> device;
        bool autoSwitchedFromMuted = false;
        if (!deviceId.empty()) {
            hr = enumerator->GetDevice(deviceId.c_str(), &device);
        }
        if (!device) {
            ResolveSmartDefaultDevice(enumerator.ptr, device, autoSwitchedFromMuted);
        }
        if (!device) {
            initError = L"No active microphone found on this Windows device.";
            readyPromise.set_value(false);
            return;
        }

        bool epMuted = false;
        int epVol = 100;
        QueryEndpointMuteAndVolume(device.ptr, epMuted, epVol);
        m_activeEndpointMuted.store(epMuted);

        {
            std::lock_guard<std::mutex> lk(m_visMutex);
            m_activeDeviceName = GetDeviceFriendlyName(device.ptr);
            if (epMuted) {
                m_activeDeviceName += L" [MUTED]";
            }
        }

        ComPtrSimple<IAudioClient> audioClient;
        hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&audioClient));
        if (FAILED(hr) || !audioClient) {
            initError = (hr == E_ACCESSDENIED)
                ? L"Microphone access denied by Windows Privacy Settings (ms-settings:privacy-microphone)."
                : L"Failed to activate microphone audio client.";
            readyPromise.set_value(false);
            return;
        }

        uint32_t captureRate = 16000;
        uint16_t captureChannels = 1;
        bool isFloatFormat = true;
        uint16_t bitsPerSample = 32;

        HANDLE sampleReadyEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        // 250ms ring buffer prevents overruns while event callback still fires every 10ms hardware period
        const REFERENCE_TIME bufferDuration = 250 * 10000;

        // Prefer native device MixFormat + our anti-aliased windowed-sinc resampler for maximum driver compatibility
        WAVEFORMATEX* mixFmt = nullptr;
        hr = E_FAIL;
        if (SUCCEEDED(audioClient->GetMixFormat(&mixFmt)) && mixFmt) {
            captureRate = mixFmt->nSamplesPerSec;
            captureChannels = (std::max<uint16_t>)(1, mixFmt->nChannels);
            bitsPerSample = mixFmt->wBitsPerSample;
            isFloatFormat = (mixFmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT);
            if (mixFmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mixFmt);
                isFloatFormat = (IsEqualGUID(ext->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) != 0);
            }

            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                bufferDuration,
                0,
                mixFmt,
                nullptr);
            CoTaskMemFree(mixFmt);
            mixFmt = nullptr;
        }

        if (FAILED(hr)) {
            // Fallback to requesting 16000 Hz Mono Float32 via Windows Audio Engine resampler
            WAVEFORMATEX desiredFmt = {};
            desiredFmt.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            desiredFmt.nChannels = 1;
            desiredFmt.nSamplesPerSec = 16000;
            desiredFmt.wBitsPerSample = 32;
            desiredFmt.nBlockAlign = 4;
            desiredFmt.nAvgBytesPerSec = 16000 * 4;

            captureRate = 16000;
            captureChannels = 1;
            isFloatFormat = true;
            bitsPerSample = 32;

            hr = audioClient->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                bufferDuration,
                0,
                &desiredFmt,
                nullptr);
        }

        if (FAILED(hr)) {
            if (sampleReadyEvent) CloseHandle(sampleReadyEvent);
            initError = (hr == E_ACCESSDENIED)
                ? L"Microphone access denied by Windows Privacy Settings (enable Let apps access your microphone)."
                : L"Failed to initialize WASAPI microphone stream.";
            readyPromise.set_value(false);
            return;
        }

        audioClient->SetEventHandle(sampleReadyEvent);

        ComPtrSimple<IAudioCaptureClient> captureClient;
        hr = audioClient->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&captureClient));
        if (FAILED(hr) || !captureClient) {
            if (sampleReadyEvent) CloseHandle(sampleReadyEvent);
            initError = L"Failed to open WASAPI capture service.";
            readyPromise.set_value(false);
            return;
        }

        hr = audioClient->Start();
        if (FAILED(hr)) {
            if (sampleReadyEvent) CloseHandle(sampleReadyEvent);
            initError = L"Failed to start microphone capture.";
            readyPromise.set_value(false);
            return;
        }

        m_capturing.store(true);
        readyPromise.set_value(true);

        // 1st-order 60 Hz high-pass filter state to strip DC offset & desk thumps
        constexpr float kPi = 3.14159265f;
        const float rc = 1.0f / (2.0f * kPi * 60.0f);
        const float dt = 1.0f / 16000.0f;
        const float hpAlpha = rc / (rc + dt);
        float prevIn = 0.0f;
        float prevOut = 0.0f;

        HANDLE waitHandles[2] = {m_stopEvent, sampleReadyEvent};
        std::vector<float> chBuf0;
        std::vector<float> chBuf1;
        std::vector<float> monoNative;

        while (!m_stopRequested.load()) {
            DWORD waitRes = WaitForMultipleObjects(2, waitHandles, FALSE, 50);
            if (waitRes == WAIT_OBJECT_0 || m_stopRequested.load()) {
                break;
            }

            UINT32 packetLength = 0;
            while (SUCCEEDED(captureClient->GetNextPacketSize(&packetLength)) && packetLength > 0) {
                BYTE* pData = nullptr;
                UINT32 numFrames = 0;
                DWORD flags = 0;

                if (FAILED(captureClient->GetBuffer(&pData, &numFrames, &flags, nullptr, nullptr))) {
                    break;
                }

                monoNative.assign(numFrames, 0.0f);
                if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && pData != nullptr && numFrames > 0) {
                    auto readSample = [&](UINT32 frameIdx, uint16_t chIdx) -> float {
                        const size_t idx = static_cast<size_t>(frameIdx) * captureChannels + chIdx;
                        if (isFloatFormat && bitsPerSample == 32) {
                            const float v = reinterpret_cast<const float*>(pData)[idx];
                            return std::isfinite(v) ? v : 0.0f;
                        }
                        if (!isFloatFormat && bitsPerSample == 16) {
                            return static_cast<float>(reinterpret_cast<const int16_t*>(pData)[idx]) / 32768.0f;
                        }
                        if (!isFloatFormat && bitsPerSample == 24) {
                            const uint8_t* b = pData + idx * 3;
                            int32_t v = (static_cast<int32_t>(b[0]) << 8) |
                                        (static_cast<int32_t>(b[1]) << 16) |
                                        (static_cast<int32_t>(b[2]) << 24);
                            return static_cast<float>(v >> 8) / 8388608.0f;
                        }
                        if (!isFloatFormat && bitsPerSample == 32) {
                            return static_cast<float>(reinterpret_cast<const int32_t*>(pData)[idx]) / 2147483648.0f;
                        }
                        return 0.0f;
                    };

                    if (captureChannels == 1) {
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            monoNative[i] = readSample(i, 0);
                        }
                    } else {
                        // Phase-cancellation-proof stereo downmix: some Realtek laptop array mics invert R = -L!
                        chBuf0.resize(numFrames);
                        chBuf1.resize(numFrames);
                        double eSum = 0.0, eDiff = 0.0, e0 = 0.0, e1 = 0.0;
                        for (UINT32 i = 0; i < numFrames; ++i) {
                            const float l = readSample(i, 0);
                            const float r = readSample(i, 1);
                            chBuf0[i] = l;
                            chBuf1[i] = r;
                            const double s = 0.5 * (static_cast<double>(l) + static_cast<double>(r));
                            const double d = 0.5 * (static_cast<double>(l) - static_cast<double>(r));
                            eSum += s * s;
                            eDiff += d * d;
                            e0 += static_cast<double>(l) * l;
                            e1 += static_cast<double>(r) * r;
                        }

                        if (eDiff > eSum * 3.0) {
                            // Out-of-phase stereo array mic: subtract instead of cancelling speech!
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                monoNative[i] = 0.5f * (chBuf0[i] - chBuf1[i]);
                            }
                        } else if (e0 > e1 * 16.0) {
                            // Right channel is dead/zero: preserve full Left amplitude without -6dB halving
                            monoNative = chBuf0;
                        } else if (e1 > e0 * 16.0) {
                            monoNative = chBuf1;
                        } else {
                            for (UINT32 i = 0; i < numFrames; ++i) {
                                monoNative[i] = 0.5f * (chBuf0[i] + chBuf1[i]);
                            }
                        }
                    }
                }

                captureClient->ReleaseBuffer(numFrames);

                std::vector<float> chunk16k = (captureRate == 16000)
                    ? monoNative
                    : WavUtils::ResampleMono(monoNative.data(), monoNative.size(), captureRate, 16000);

                if (!chunk16k.empty()) {
                    float localPeak = 0.0f;
                    double sqSum = 0.0;
                    for (float& s : chunk16k) {
                        localPeak = (std::max)(localPeak, std::abs(s));
                        float y = hpAlpha * (prevOut + s - prevIn);
                        prevIn = s;
                        prevOut = y;
                        s = std::clamp(y, -1.0f, 1.0f);
                        sqSum += static_cast<double>(s) * static_cast<double>(s);
                    }

                    float prevPeak = m_peakSignalSeen.load();
                    while (localPeak > prevPeak && !m_peakSignalSeen.compare_exchange_weak(prevPeak, localPeak)) {}
                    m_capturedSamplesTotal.fetch_add(chunk16k.size());

                    const float rms = static_cast<float>(std::sqrt(sqSum / static_cast<double>(chunk16k.size())));
                    m_currentRms.store(rms);
                    UpdateVisualBars(chunk16k.data(), chunk16k.size(), rms);

                    if (m_callback) {
                        m_callback(chunk16k.data(), chunk16k.size(), rms);
                    }
                }
            }
        }

        audioClient->Stop();
        if (sampleReadyEvent) CloseHandle(sampleReadyEvent);
        m_capturing.store(false);
        m_currentRms.store(0.0f);
    });

    const bool ok = readyFuture.get();
    if (!ok) {
        if (m_thread.joinable()) m_thread.join();
        if (outError) *outError = initError;
    }
    return ok;
}

void AudioCapture::Stop() {
    m_stopRequested.store(true);
    if (m_stopEvent) SetEvent(m_stopEvent);
    if (m_thread.joinable()) {
        m_thread.join();
    }
    m_capturing.store(false);
    m_currentRms.store(0.0f);
    std::lock_guard<std::mutex> lk(m_visMutex);
    m_visualBars.fill(0.04f);
}

void AudioCapture::UpdateVisualBars(const float* samples, size_t count, float rms) {
    std::lock_guard<std::mutex> lk(m_visMutex);
    const size_t bucketSize = (std::max)(size_t(1), count / 16);

    for (size_t b = 0; b < 16; ++b) {
        const size_t start = (b * count) / 16;
        const size_t end = (std::min)(count, start + bucketSize);
        float peak = 0.0f;
        for (size_t i = start; i < end; ++i) {
            peak = (std::max)(peak, std::abs(samples[i]));
        }
        // Center-weighted aesthetic envelope like macOS Dictation waveform
        const float distFromCenter = std::abs(static_cast<float>(b) - 7.5f) / 7.5f;
        const float bell = 1.0f - 0.38f * distFromCenter * distFromCenter;
        float target = std::clamp((peak * 4.5f + rms * 3.5f) * bell, 0.05f, 1.0f);

        // Fast attack, smooth spring decay
        if (target > m_visualBars[b]) {
            m_visualBars[b] = m_visualBars[b] * 0.30f + target * 0.70f;
        } else {
            m_visualBars[b] = m_visualBars[b] * 0.72f + target * 0.28f;
        }
    }
}

std::array<float, 16> AudioCapture::GetVisualBars() const {
    std::lock_guard<std::mutex> lk(m_visMutex);
    return m_visualBars;
}

std::wstring AudioCapture::GetActiveDeviceName() const {
    std::lock_guard<std::mutex> lk(m_visMutex);
    return m_activeDeviceName;
}

} // namespace wd
