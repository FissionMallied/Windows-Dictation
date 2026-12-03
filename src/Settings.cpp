#include "Settings.h"
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>

namespace fs = std::filesystem;

namespace wd {

std::wstring SettingsManager::Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return L"";
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return L"";
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::string SettingsManager::WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return "";
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring SettingsManager::GetExecutableDir() {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0) return L".";
    return fs::path(buf).parent_path().wstring();
}

std::wstring SettingsManager::GetProjectRootDir() {
    fs::path exeDir(GetExecutableDir());
    // Installed layout has bundled models\ggml-silero-v6.2.0.bin directly under exeDir
    if (fs::exists(exeDir / L"models" / L"ggml-silero-v6.2.0.bin") ||
        fs::exists(exeDir / L"models" / L"ggml-large-v3-turbo-q5_0.bin")) {
        return exeDir.wstring();
    }
    // Walk up parent levels for Visual Studio build\bin\Release (or Debug) layout
    fs::path cur = exeDir;
    for (int i = 0; i < 4; ++i) {
        if (fs::exists(cur / L"WinDictate.sln") ||
            fs::exists(cur / L"models" / L"ggml-silero-v6.2.0.bin")) {
            return cur.wstring();
        }
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return exeDir.wstring();
}

static bool IsDirectoryWritable(const fs::path& dir) {
    fs::path probe = dir / (L".wd_write_probe_" + std::to_wstring(GetCurrentProcessId()));
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    CloseHandle(h);
    return true;
}

std::wstring SettingsManager::GetUserDataDir() {
    static std::wstring s_cachedDir;
    if (!s_cachedDir.empty()) return s_cachedDir;

    fs::path root(GetProjectRootDir());
    if (IsDirectoryWritable(root)) {
        s_cachedDir = root.wstring();
        return s_cachedDir;
    }

    wchar_t localAppData[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, static_cast<DWORD>(std::size(localAppData)));
    fs::path fallback = (n > 0) ? (fs::path(localAppData) / L"WinDictate") : root;
    std::error_code ec;
    fs::create_directories(fallback, ec);
    s_cachedDir = fallback.wstring();
    return s_cachedDir;
}

std::wstring SettingsManager::GetBundledModelsDir() {
    return (fs::path(GetProjectRootDir()) / L"models").wstring();
}

std::wstring SettingsManager::GetModelsDir() {
    fs::path modelsDir = fs::path(GetUserDataDir()) / L"models";
    std::error_code ec;
    fs::create_directories(modelsDir, ec);
    return modelsDir.wstring();
}

std::wstring SettingsManager::GetCudaPluginDir() {
    fs::path exeDir(GetExecutableDir());
    if (fs::exists(exeDir / L"cuda" / L"whisper.dll")) {
        return (exeDir / L"cuda").wstring();
    }
    fs::path root(GetProjectRootDir());
    return (root / L"cuda").wstring();
}

std::wstring SettingsManager::GetSettingsFilePath() {
    return (fs::path(GetUserDataDir()) / L"WinDictate.ini").wstring();
}

const std::vector<LanguageOption>& SettingsManager::GetSupportedLanguages() {
    static const std::vector<LanguageOption> langs = {
        {"en",   L"English (en)"},
        {"auto", L"Auto-Detect (99 Languages)"},
        {"hi",   L"Hindi (hi)"},
        {"es",   L"Spanish (es)"},
        {"fr",   L"French (fr)"},
        {"de",   L"German (de)"},
        {"it",   L"Italian (it)"},
        {"pt",   L"Portuguese (pt)"},
        {"ja",   L"Japanese (ja)"},
        {"ko",   L"Korean (ko)"},
        {"zh",   L"Chinese (zh)"},
        {"ar",   L"Arabic (ar)"},
        {"ru",   L"Russian (ru)"}
    };
    return langs;
}

std::wstring SettingsManager::GetLanguageDisplayName(const std::string& code) {
    for (const auto& l : GetSupportedLanguages()) {
        if (code == l.code) return l.displayName;
    }
    return Utf8ToWide(code);
}

std::wstring SettingsManager::GetTriggerModeDisplayName(TriggerMode mode) {
    switch (mode) {
    case TriggerMode::HybridBoth:
        return L"Double-Tap Ctrl + Ctrl+Shift+Space (Toggle & Hold)";
    case TriggerMode::DoubleTapRightCtrl:
        return L"Double-Tap Ctrl Only (macOS Style — Left or Right Ctrl)";
    case TriggerMode::ChordToggleOnly:
        return L"Ctrl+Shift+Space (Toggle Start/Stop)";
    case TriggerMode::ChordHoldOnly:
        return L"Ctrl+Shift+Space (Hold Push-to-Talk)";
    default:
        return L"Double-Tap Ctrl + Ctrl+Shift+Space";
    }
}

static std::string Trim(const std::string& s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

AppSettings SettingsManager::Load() {
    AppSettings s;
    std::ifstream in(fs::path(GetSettingsFilePath()), std::ios::binary);
    if (!in.is_open()) {
        return s;
    }

    std::string line;
    while (std::getline(in, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));

        try {
            if (key == "activeModelId" && !val.empty()) s.activeModelId = val;
            else if (key == "language" && !val.empty()) s.language = val;
            else if (key == "computeBackend") s.computeBackend = static_cast<BackendPreference>(std::clamp(std::stoi(val), 0, 1));
            else if (key == "triggerMode") s.triggerMode = static_cast<TriggerMode>(std::clamp(std::stoi(val), 0, 3));
            else if (key == "injectionMode") s.injectionMode = static_cast<InjectionMode>(std::clamp(std::stoi(val), 0, 1));
            else if (key == "microphoneDeviceId") s.microphoneDeviceId = Utf8ToWide(val);
            else if (key == "autoCommitOnPause") s.autoCommitOnPause = (val == "1" || val == "true");
            else if (key == "pauseDurationMs") s.pauseDurationMs = std::clamp(std::stoi(val), 450, 3500);
            else if (key == "voiceCommands") s.voiceCommands = (val == "1" || val == "true");
            else if (key == "showFloatingHud") s.showFloatingHud = (val == "1" || val == "true");
            else if (key == "soundEffects") s.soundEffects = (val == "1" || val == "true");
            else if (key == "minimizeToTray") s.minimizeToTray = (val == "1" || val == "true");
            else if (key == "translateToEnglish") s.translateToEnglish = (val == "1" || val == "true");
            else if (key == "hudPosX") s.hudPosX = std::stoi(val);
            else if (key == "hudPosY") s.hudPosY = std::stoi(val);
        } catch (...) {
        }
    }
    return s;
}

bool SettingsManager::Save(const AppSettings& s) {
    std::ofstream out(fs::path(GetSettingsFilePath()), std::ios::binary | std::ios::trunc);
    if (!out.is_open()) return false;

    out << "# WinDictate Configuration\r\n"
        << "[WinDictate]\r\n"
        << "activeModelId=" << s.activeModelId << "\r\n"
        << "language=" << s.language << "\r\n"
        << "computeBackend=" << static_cast<int>(s.computeBackend) << "\r\n"
        << "triggerMode=" << static_cast<int>(s.triggerMode) << "\r\n"
        << "injectionMode=" << static_cast<int>(s.injectionMode) << "\r\n"
        << "microphoneDeviceId=" << WideToUtf8(s.microphoneDeviceId) << "\r\n"
        << "autoCommitOnPause=" << (s.autoCommitOnPause ? "1" : "0") << "\r\n"
        << "pauseDurationMs=" << s.pauseDurationMs << "\r\n"
        << "voiceCommands=" << (s.voiceCommands ? "1" : "0") << "\r\n"
        << "showFloatingHud=" << (s.showFloatingHud ? "1" : "0") << "\r\n"
        << "soundEffects=" << (s.soundEffects ? "1" : "0") << "\r\n"
        << "minimizeToTray=" << (s.minimizeToTray ? "1" : "0") << "\r\n"
        << "translateToEnglish=" << (s.translateToEnglish ? "1" : "0") << "\r\n"
        << "hudPosX=" << s.hudPosX << "\r\n"
        << "hudPosY=" << s.hudPosY << "\r\n";
    return out.good();
}

} // namespace wd
