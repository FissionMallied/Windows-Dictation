#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <array>
#include <atomic>
#include <thread>
#include <mutex>
#include <functional>

namespace wd {

enum class MicPrivacyState {
    Allowed = 0,
    BlockedGlobalOrUser = 1,
    BlockedDesktopApps = 2
};

struct AudioDeviceInfo {
    std::wstring id;         // Empty string = System Default Microphone (Smart Auto)
    std::wstring name;       // Friendly display name (includes [MUTED] tag if muted)
    bool isDefault = false;
    bool isMuted = false;
    int volumePercent = 100;
    bool isVirtual = false;
};

class AudioCapture {
public:
    using AudioChunkCallback = std::function<void(const float* samples16k, size_t count, float rmsLevel)>;

    AudioCapture();
    ~AudioCapture();

    // Read-only check of Windows 10/11 Microphone Privacy Settings (CapabilityAccessManager ConsentStore).
    static MicPrivacyState CheckWindowsMicrophonePrivacy();

    // Enumerates all active WASAPI microphone capture endpoints (first item is always "System Default Microphone").
    static std::vector<AudioDeviceInfo> EnumerateMicrophones();

    // Unmutes the specified microphone endpoint (empty = System Default) via documented IAudioEndpointVolume API.
    static bool UnmuteMicrophoneEndpoint(const std::wstring& deviceId);

    // Starts low-latency WASAPI capture on the requested deviceId (empty = System Default with smart unmuted fallback).
    bool Start(const std::wstring& deviceId, AudioChunkCallback onAudioChunk, std::wstring* outError = nullptr);
    void Stop();

    bool IsCapturing() const { return m_capturing.load(); }
    float GetCurrentRms() const { return m_currentRms.load(); }
    bool IsActiveEndpointMuted() const { return m_activeEndpointMuted.load(); }

    // True if capture has run for >= 900 ms and every single sample received from Windows was exact 0.000000
    // (indicating Windows Microphone Privacy is blocking audio or hardware mic mute switch is engaged).
    bool IsReceivingZeroSignal() const;

    // Returns 16 smoothed visual bar heights in [0.0f, 1.0f] for the 60fps macOS floating pill & Studio meter.
    std::array<float, 16> GetVisualBars() const;
    std::wstring GetActiveDeviceName() const;

private:
    void UpdateVisualBars(const float* samples, size_t count, float rms);

    std::atomic<bool> m_capturing{false};
    std::atomic<bool> m_stopRequested{false};
    std::atomic<float> m_currentRms{0.0f};
    std::atomic<bool> m_activeEndpointMuted{false};
    std::atomic<float> m_peakSignalSeen{0.0f};
    std::atomic<uint64_t> m_capturedSamplesTotal{0};

    HANDLE m_stopEvent = nullptr;
    std::thread m_thread;

    AudioChunkCallback m_callback;

    mutable std::mutex m_visMutex;
    std::array<float, 16> m_visualBars{};
    std::wstring m_activeDeviceName = L"System Default Microphone";
};

} // namespace wd
