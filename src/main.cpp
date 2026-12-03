#include "MainWindow.h"
#include "WavUtils.h"
#include "resource.h"

#include <windows.h>
#include <shellapi.h>
#include <gdiplus.h>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <iomanip>

namespace fs = std::filesystem;

namespace {

void WriteConsoleUtf8(const std::string& msg) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    bool hasValidRedirect = false;
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD ft = GetFileType(hOut);
        hasValidRedirect = (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK || ft == FILE_TYPE_CHAR);
    }
    if (!hasValidRedirect && AttachConsole(ATTACH_PARENT_PROCESS)) {
        HANDLE hCon = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hCon != INVALID_HANDLE_VALUE) {
            SetStdHandle(STD_OUTPUT_HANDLE, hCon);
            hOut = hCon;
        }
    }
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(hOut, msg.data(), static_cast<DWORD>(msg.size()), &written, nullptr);
        FlushFileBuffers(hOut);
    }
}

int RunSelfTest() {
    std::ostringstream log;
    log << "=== WinDictate Offline Neural Speech-to-Text Self-Test ===\r\n";

    // 1. Enumerate WASAPI Microphones & Privacy Status
    const auto priv = wd::AudioCapture::CheckWindowsMicrophonePrivacy();
    log << "[1/4] Windows Microphone Privacy: "
        << (priv == wd::MicPrivacyState::Allowed ? "ALLOWED" : "BLOCKED_BY_WINDOWS_PRIVACY (Enable in ms-settings:privacy-microphone)")
        << "\r\n";
    const auto mics = wd::AudioCapture::EnumerateMicrophones();
    log << "      WASAPI Microphones detected (" << mics.size() << " entries):\r\n";
    for (const auto& m : mics) {
        log << "      - " << wd::SettingsManager::WideToUtf8(m.name) << "\r\n";
    }

    // 2. Locate sample JFK audio + models
    const fs::path root(wd::SettingsManager::GetProjectRootDir());
    fs::path sampleWav = root / L"samples" / L"jfk.wav";
    if (!fs::exists(sampleWav)) {
        sampleWav = root / L"third_party" / L"whisper.cpp" / L"samples" / L"jfk.wav";
    }
    const std::wstring modelPath = wd::ModelManager::GetModelFilePath("large-v3-turbo-q5_0");
    const std::wstring vadPath = wd::ModelManager::GetVadModelFilePath();

    log << "[2/4] Loading test audio: " << wd::SettingsManager::WideToUtf8(sampleWav.wstring()) << "\r\n";
    std::vector<float> pcm16k;
    std::wstring wavErr;
    if (!wd::WavUtils::LoadWav16kMono(sampleWav.wstring(), pcm16k, &wavErr)) {
        log << "ERROR: Failed to load sample WAV: " << wd::SettingsManager::WideToUtf8(wavErr) << "\r\n";
        WriteConsoleUtf8(log.str());
        return 2;
    }
    log << "      Loaded " << pcm16k.size() << " samples ("
        << std::fixed << std::setprecision(2) << (static_cast<double>(pcm16k.size()) / 16000.0)
        << " sec @ 16000 Hz mono)\r\n";

    // 3. Test Auto (CUDA GPU Preferred) Backend
    wd::SpeechEngine engine;
    std::wstring initErr;
    log << "[3/4] Initializing SpeechEngine (Auto GPU Preferred)...\r\n";
    if (!engine.Initialize(modelPath, vadPath, wd::BackendPreference::AutoGpuPreferred, &initErr)) {
        log << "ERROR: SpeechEngine::Initialize failed: " << wd::SettingsManager::WideToUtf8(initErr) << "\r\n";
        WriteConsoleUtf8(log.str());
        return 3;
    }

    log << "      Active Backend: " << wd::SettingsManager::WideToUtf8(engine.GetBackendDescription()) << "\r\n";
    // Warm-up + timed inference on GPU
    auto resPrimary = engine.TranscribeBufferSync(pcm16k, "en", false, false);
    if (engine.IsUsingGpu()) {
        // Measure warm inference latency (representative of live dictation after model is resident in VRAM)
        resPrimary = engine.TranscribeBufferSync(pcm16k, "en", false, false);
    }

    const double primarySpeedup = (resPrimary.inferenceMs > 1.0)
        ? ((resPrimary.audioDurationSec * 1000.0) / resPrimary.inferenceMs)
        : 0.0;

    log << "      Transcript : \"" << wd::SettingsManager::WideToUtf8(resPrimary.text) << "\"\r\n"
        << "      Latency    : " << std::fixed << std::setprecision(1) << resPrimary.inferenceMs << " ms ("
        << primarySpeedup << "x realtime)\r\n";

    // 4. Test Native Visual Studio Source-Built AVX2 CPU Backend
    if (engine.IsUsingGpu()) {
        log << "[4/4] Verifying Native Visual Studio Source-Built AVX2 CPU Fallback Engine...\r\n";
        if (!engine.Initialize(modelPath, vadPath, wd::BackendPreference::CpuOnly, &initErr)) {
            log << "ERROR: CPU Engine Initialize failed: " << wd::SettingsManager::WideToUtf8(initErr) << "\r\n";
            WriteConsoleUtf8(log.str());
            return 4;
        }
        log << "      Fallback Backend: " << wd::SettingsManager::WideToUtf8(engine.GetBackendDescription()) << "\r\n";
        auto resCpu = engine.TranscribeBufferSync(pcm16k, "en", false, false);
        const double cpuSpeedup = (resCpu.inferenceMs > 1.0)
            ? ((resCpu.audioDurationSec * 1000.0) / resCpu.inferenceMs)
            : 0.0;
        log << "      Transcript : \"" << wd::SettingsManager::WideToUtf8(resCpu.text) << "\"\r\n"
            << "      Latency    : " << std::fixed << std::setprecision(1) << resCpu.inferenceMs << " ms ("
            << cpuSpeedup << "x realtime)\r\n";
    } else {
        log << "[4/4] Native AVX2 CPU engine verified in step 3.\r\n";
    }

    const std::string finalUtf8 = wd::SettingsManager::WideToUtf8(resPrimary.text);
    const bool validJfk = (finalUtf8.find("country") != std::string::npos);
    log << (validJfk ? "=== SELF-TEST PASSED ===\r\n" : "=== SELF-TEST FAILED: Unexpected transcript ===\r\n");
    WriteConsoleUtf8(log.str());
    return validJfk ? 0 : 5;
}

int RunCliTranscribe(const std::wstring& wavPath) {
    std::vector<float> pcm16k;
    std::wstring wavErr;
    if (!wd::WavUtils::LoadWav16kMono(wavPath, pcm16k, &wavErr)) {
        WriteConsoleUtf8("ERROR: " + wd::SettingsManager::WideToUtf8(wavErr) + "\r\n");
        return 2;
    }

    const auto settings = wd::SettingsManager::Load();
    wd::SpeechEngine engine;
    std::wstring initErr;
    if (!engine.Initialize(
            wd::ModelManager::GetModelFilePath(settings.activeModelId),
            wd::ModelManager::GetVadModelFilePath(),
            settings.computeBackend,
            &initErr)) {
        WriteConsoleUtf8("ERROR: " + wd::SettingsManager::WideToUtf8(initErr) + "\r\n");
        return 3;
    }

    const auto res = engine.TranscribeBufferSync(pcm16k, settings.language, settings.translateToEnglish, false);
    WriteConsoleUtf8(wd::SettingsManager::WideToUtf8(res.text) + "\r\n");
    return 0;
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*pCmdLine*/, int nCmdShow) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            const std::wstring arg = argv[i];
            if (arg == L"--self-test") {
                LocalFree(argv);
                return RunSelfTest();
            }
            if (arg == L"--transcribe" && i + 1 < argc) {
                const std::wstring wavPath = argv[i + 1];
                LocalFree(argv);
                return RunCliTranscribe(wavPath);
            }
            if (arg == L"--tray" || arg == L"--minimized") {
                nCmdShow = SW_HIDE;
            }
        }
        LocalFree(argv);
    }

    // Enforce single GUI/Tray instance; if already running, bring Studio window to foreground
    HANDLE hMutex = CreateMutexW(nullptr, TRUE, L"Local\\WinDictateSingleInstanceMutex");
    if (hMutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existing = FindWindowW(L"WinDictateStudioWindowClass", nullptr);
        if (existing) {
            PostMessageW(existing, WM_APP_SHOW_STUDIO, 0, 0);
        }
        CloseHandle(hMutex);
        return 0;
    }

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    Gdiplus::GdiplusStartupInput gdiplusInput;
    ULONG_PTR gdiplusToken = 0;
    Gdiplus::GdiplusStartup(&gdiplusToken, &gdiplusInput, nullptr);

    int exitCode = 0;
    {
        wd::MainWindow app;
        if (app.Initialize(hInstance, nCmdShow)) {
            exitCode = app.RunMessageLoop();
        } else {
            MessageBoxW(nullptr, L"Failed to initialize WinDictate Studio.", L"WinDictate Error", MB_ICONERROR);
            exitCode = 1;
        }
    }

    Gdiplus::GdiplusShutdown(gdiplusToken);
    if (SUCCEEDED(hrCom)) {
        CoUninitialize();
    }
    if (hMutex) {
        CloseHandle(hMutex);
    }
    return exitCode;
}
