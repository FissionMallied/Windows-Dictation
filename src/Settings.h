#pragma once

#include <windows.h>
#include <string>
#include <vector>

namespace wd {

enum class TriggerMode : int {
    HybridBoth = 0,         // Double-tap Right Ctrl + Ctrl+Shift+Space (Tap toggle / Hold push-to-talk)
    DoubleTapRightCtrl = 1, // macOS-style double-tap Right Ctrl only
    ChordToggleOnly = 2,    // Ctrl+Shift+Space toggle only
    ChordHoldOnly = 3       // Ctrl+Shift+Space push-to-talk hold only
};

enum class BackendPreference : int {
    AutoGpuPreferred = 0,   // Use CUDA GPU plugin if available, fallback to native AVX2 CPU
    CpuOnly = 1             // Force native Visual Studio source-built AVX2 + OpenMP CPU engine
};

enum class InjectionMode : int {
    DirectUnicode = 0,      // Zero-clipboard Unicode SendInput keystrokes
    ClipboardPaste = 1      // Save clipboard -> Ctrl+V paste -> Restore clipboard
};

struct AppSettings {
    std::string activeModelId = "large-v3-turbo-q5_0";
    std::string language = "en"; // "en", "auto", "es", "fr", "de", "hi", "ja", "zh", etc.
    BackendPreference computeBackend = BackendPreference::AutoGpuPreferred;
    TriggerMode triggerMode = TriggerMode::HybridBoth;
    InjectionMode injectionMode = InjectionMode::DirectUnicode;
    std::wstring microphoneDeviceId; // Empty = System Default Microphone

    bool autoCommitOnPause = true;   // Hands-free sentence typing on natural speech pause
    int pauseDurationMs = 1050;      // Silence duration (ms) to commit an utterance
    bool voiceCommands = true;       // "new line", "new paragraph", "scratch that"
    bool showFloatingHud = true;     // macOS-style translucent floating microphone pill
    bool soundEffects = true;        // Soft pleasant dictation start/stop chime
    bool minimizeToTray = true;      // Keep running in System Tray when Studio window closes
    bool translateToEnglish = false; // Whisper speech translation to English

    int hudPosX = -1;                // -1 = auto center above taskbar on active monitor
    int hudPosY = -1;
};

struct LanguageOption {
    const char* code;
    const wchar_t* displayName;
};

class SettingsManager {
public:
    static std::wstring GetExecutableDir();
    static std::wstring GetProjectRootDir();
    static std::wstring GetUserDataDir();
    static std::wstring GetBundledModelsDir();
    static std::wstring GetModelsDir();
    static std::wstring GetCudaPluginDir();
    static std::wstring GetSettingsFilePath();

    static std::wstring Utf8ToWide(const std::string& utf8);
    static std::string WideToUtf8(const std::wstring& wide);

    static const std::vector<LanguageOption>& GetSupportedLanguages();
    static std::wstring GetLanguageDisplayName(const std::string& code);
    static std::wstring GetTriggerModeDisplayName(TriggerMode mode);

    static AppSettings Load();
    static bool Save(const AppSettings& s);
};

} // namespace wd
