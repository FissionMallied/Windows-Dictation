#include "MainWindow.h"
#include "AppIconGenerator.h"
#include "GlobalHotkey.h"
#include "WavUtils.h"
#include "resource.h"

#include <dwmapi.h>
#include <commdlg.h>
#include <windowsx.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <chrono>
#include <ctime>
#include <cmath>
#include <algorithm>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shell32.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

namespace fs = std::filesystem;

namespace wd {

namespace {

constexpr wchar_t kStudioClassName[] = L"WinDictateStudioWindowClass";
constexpr UINT_PTR kUiRefreshTimerId = 2001;

// Control IDs
enum ControlId : int {
    CTL_NONE = 0,
    CTL_BTN_START_STOP = 10,
    CTL_BTN_OPEN_WAV   = 11,
    CTL_BTN_CYCLE_LANG = 12,
    CTL_TAB_DICTATION  = 20,
    CTL_TAB_MODELS     = 21,
    CTL_TAB_SETTINGS   = 22,

    CTL_BTN_COPY_LATEST   = 30,
    CTL_BTN_RETYPE_LATEST = 31,
    CTL_BTN_EXPORT_TXT    = 32,
    CTL_BTN_CLEAR_HISTORY = 33,
    CTL_BTN_COPY_HISTORY_BASE = 1000, // + index

    CTL_BTN_TOGGLE_BACKEND = 40,
    CTL_BTN_MODEL_ACTIVATE = 2000,    // payload = modelId
    CTL_BTN_MODEL_DOWNLOAD = 2100,    // payload = modelId
    CTL_BTN_MODEL_CANCEL   = 2200,

    CTL_BTN_CYCLE_MIC      = 50,
    CTL_BTN_REFRESH_MICS   = 51,
    CTL_BTN_CYCLE_TRIGGER  = 52,
    CTL_BTN_CYCLE_INJECT   = 53,
    CTL_BTN_CYCLE_PAUSE_MS = 54,
    CTL_BTN_RESET_HUD_POS  = 55,
    CTL_BTN_OPEN_MIC_PRIVACY = 56,
    CTL_BTN_UNMUTE_MIC       = 57,
    CTL_BTN_OPEN_SOUND_CPL   = 58,

    CTL_TOGGLE_AUTOCOMMIT  = 60,
    CTL_TOGGLE_VOICECMD    = 61,
    CTL_TOGGLE_HUD         = 62,
    CTL_TOGGLE_CHIME       = 63,
    CTL_TOGGLE_TRANSLATE   = 64,
    CTL_TOGGLE_TRAY        = 65
};

D2D1_COLOR_F Rgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    return D2D1::ColorF(static_cast<float>(r) / 255.0f,
                        static_cast<float>(g) / 255.0f,
                        static_cast<float>(b) / 255.0f,
                        a);
}

std::wstring FormatNowTimestamp() {
    auto now = std::chrono::system_clock::now();
    std::time_t tt = std::chrono::system_clock::to_time_t(now);
    std::tm localTm = {};
    localtime_s(&localTm, &tt);
    wchar_t buf[32] = {};
    std::wcsftime(buf, std::size(buf), L"%I:%M:%S %p", &localTm);
    return buf;
}

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

MainWindow* g_mainWinInstance = nullptr;

} // namespace

MainWindow::MainWindow() {
    g_mainWinInstance = this;
}

MainWindow::~MainWindow() {
    if (m_fgWinEventHook) {
        UnhookWinEvent(m_fgWinEventHook);
        m_fgWinEventHook = nullptr;
    }
    if (g_mainWinInstance == this) {
        g_mainWinInstance = nullptr;
    }
    GlobalHotkey::Uninstall();
    RemoveTrayIcon();
    m_hud.Destroy();
    m_audio.Stop();
    m_models.CancelDownload();
    m_engine.Shutdown();

    DiscardDeviceResources();
    SafeRelease(m_fmtTitle);
    SafeRelease(m_fmtH2);
    SafeRelease(m_fmtBody);
    SafeRelease(m_fmtBodyBold);
    SafeRelease(m_fmtSmall);
    SafeRelease(m_fmtCenterBold);
    SafeRelease(m_dwriteFactory);
    SafeRelease(m_d2dFactory);

    if (m_iconIdle) DestroyIcon(m_iconIdle);
    if (m_iconRecording) DestroyIcon(m_iconRecording);
}

bool MainWindow::Initialize(HINSTANCE hInst, int nCmdShow) {
    m_hInst = hInst;
    m_settings = SettingsManager::Load();
    m_microphones = AudioCapture::EnumerateMicrophones();
    m_micPrivacyState = AudioCapture::CheckWindowsMicrophonePrivacy();

    // Capture whatever editor window was focused right before launching WinDictate
    HWND initialFg = GetForegroundWindow();

    if (!InitD2D()) {
        return false;
    }

    m_iconIdle = AppIconGenerator::CreateMicrophoneIcon(64, false);
    m_iconRecording = AppIconGenerator::CreateMicrophoneIcon(64, true);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &MainWindow::WndProc;
    wc.hInstance = hInst;
    wc.hIcon = m_iconIdle ? m_iconIdle : LoadIconW(hInst, MAKEINTRESOURCEW(IDI_APP_ICON));
    wc.hIconSm = wc.hIcon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kStudioClassName;
    RegisterClassExW(&wc);

    m_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    // Center 980x700 DIP window on primary work area
    HDC screenDc = GetDC(nullptr);
    int dpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);
    m_dpi = (dpi > 0) ? static_cast<UINT>(dpi) : 96;
    const float scale = static_cast<float>(m_dpi) / 96.0f;

    const int winW = static_cast<int>(980.0f * scale);
    const int winH = static_cast<int>(700.0f * scale);
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int winX = work.left + ((work.right - work.left) - winW) / 2;
    const int winY = work.top + ((work.bottom - work.top) - winH) / 2;

    m_hwnd = CreateWindowExW(
        WS_EX_APPWINDOW,
        kStudioClassName,
        L"WinDictate — Offline Neural Dictation Studio",
        WS_OVERLAPPEDWINDOW,
        winX, winY, winW, winH,
        nullptr, nullptr, hInst, this);

    if (!m_hwnd) {
        return false;
    }

    // Apply Windows 11 Immersive Dark Titlebar & Rounded Corners
    BOOL darkMode = TRUE;
    DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &darkMode, sizeof(darkMode));
    DWORD cornerPref = 2; // DWMWCP_ROUND
    DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &cornerPref, sizeof(cornerPref));

    // Setup Floating macOS HUD, System Tray, Foreground Window Tracker, and Global Hotkeys
    m_hud.Create(hInst, m_hwnd);
    InitTrayIcon();
    GlobalHotkey::Install(m_hwnd, m_settings.triggerMode);
    UpdateTrackedExternalWindow(initialFg);
    m_fgWinEventHook = SetWinEventHook(
        EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
        nullptr, &MainWindow::ForegroundWinEventProc,
        0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

    // Wire SpeechEngine callbacks (marshal cleanly onto UI thread via PostMessageW)
    m_engine.SetCallbacks(
        [this](const TranscriptionResult& res) {
            {
                std::lock_guard<std::mutex> lk(m_resultMutex);
                m_pendingResults.push_back(res);
            }
            PostMessageW(m_hwnd, WM_APP_TRANSCRIPTION_READY, 0, 0);
        },
        [this](const std::wstring& partial) {
            {
                std::lock_guard<std::mutex> lk(m_resultMutex);
                m_pendingPartial = partial;
            }
            PostMessageW(m_hwnd, WM_APP_PARTIAL_PREVIEW, 0, 0);
        },
        [this](const std::wstring& status) {
            {
                std::lock_guard<std::mutex> lk(m_resultMutex);
                m_pendingEngineStatus = status;
            }
            PostMessageW(m_hwnd, WM_APP_ENGINE_STATUS, 0, 0);
        });

    ShowWindow(m_hwnd, nCmdShow);
    UpdateWindow(m_hwnd);
    SetTimer(m_hwnd, kUiRefreshTimerId, 33, nullptr); // 30 FPS UI meter & foreign window tracker

    // Load default model asynchronously so window opens instantaneously (<15ms)!
    LoadEngineAsync(m_settings.activeModelId, m_settings.computeBackend);
    return true;
}

int MainWindow::RunMessageLoop() {
    MSG msg = {};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

bool MainWindow::InitD2D() {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &m_d2dFactory))) {
        return false;
    }
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(&m_dwriteFactory)))) {
        return false;
    }

    auto makeFmt = [&](float sizePt, DWRITE_FONT_WEIGHT weight, IDWriteTextFormat** outFmt, bool center = false) {
        m_dwriteFactory->CreateTextFormat(
            L"Segoe UI Variable Display", nullptr, weight,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
            sizePt, L"en-us", outFmt);
        if (!*outFmt) {
            m_dwriteFactory->CreateTextFormat(
                L"Segoe UI", nullptr, weight,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                sizePt, L"en-us", outFmt);
        }
        if (*outFmt && center) {
            (*outFmt)->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            (*outFmt)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    };

    makeFmt(21.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtTitle);
    makeFmt(15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtH2);
    makeFmt(13.5f, DWRITE_FONT_WEIGHT_NORMAL, &m_fmtBody);
    makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtBodyBold);
    makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, &m_fmtSmall);
    makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtCenterBold, true);

    return m_fmtBody != nullptr;
}

void MainWindow::DiscardDeviceResources() {
    SafeRelease(m_brush);
    SafeRelease(m_rt);
}

bool MainWindow::EnsureRenderTarget() {
    if (m_rt) return true;
    RECT rc = {};
    GetClientRect(m_hwnd, &rc);
    D2D1_SIZE_U size = D2D1::SizeU(rc.right - rc.left, rc.bottom - rc.top);

    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties();
    rtProps.dpiX = static_cast<float>(m_dpi);
    rtProps.dpiY = static_cast<float>(m_dpi);

    if (FAILED(m_d2dFactory->CreateHwndRenderTarget(
            rtProps, D2D1::HwndRenderTargetProperties(m_hwnd, size), &m_rt))) {
        return false;
    }
    m_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE);
    m_rt->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &m_brush);
    return m_brush != nullptr;
}

void MainWindow::LoadEngineAsync(const std::string& modelId, BackendPreference backendPref) {
    if (m_engineLoading) return;
    if (m_isDictating) StopDictation(false);

    if (!ModelManager::IsModelDownloaded(modelId)) {
        m_statusBanner = L"Model '" + SettingsManager::Utf8ToWide(modelId) + L"' is not downloaded yet — open the Models tab to download it.";
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return;
    }

    m_engineLoading = true;
    m_statusBanner = L"Loading " + SettingsManager::Utf8ToWide(modelId) + L" into neural inference engine…";
    InvalidateRect(m_hwnd, nullptr, FALSE);

    const std::wstring modelPath = ModelManager::GetModelFilePath(modelId);
    const std::wstring vadPath = ModelManager::GetVadModelFilePath();

    std::thread([this, modelPath, vadPath, backendPref]() {
        std::wstring err;
        bool ok = m_engine.Initialize(modelPath, vadPath, backendPref, &err);
        std::wstring msg = ok
            ? (L"Ready • " + m_engine.GetLoadedModelName() + L" • " + m_engine.GetBackendDescription())
            : (L"Engine Error: " + err);
        {
            std::lock_guard<std::mutex> lk(m_resultMutex);
            m_pendingEngineStatus = msg;
        }
        PostMessageW(m_hwnd, WM_APP_ENGINE_STATUS, ok ? 1 : 0, 0);
    }).detach();
}

void CALLBACK MainWindow::ForegroundWinEventProc(HWINEVENTHOOK /*hHook*/, DWORD event, HWND hwnd,
                                                 LONG idObject, LONG /*idChild*/, DWORD /*dwEventThread*/, DWORD /*dwmsEventTime*/) {
    if (event == EVENT_SYSTEM_FOREGROUND && idObject == OBJID_WINDOW && g_mainWinInstance) {
        g_mainWinInstance->UpdateTrackedExternalWindow(hwnd);
    }
}

bool MainWindow::IsValidExternalTargetWindow(HWND hwnd) const {
    if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;
    if (hwnd == m_hwnd || hwnd == m_hud.GetHwnd()) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == GetCurrentProcessId()) return false;

    wchar_t cls[128] = {};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) > 0) {
        if (_wcsicmp(cls, L"Shell_TrayWnd") == 0 ||
            _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0 ||
            _wcsicmp(cls, L"NotifyIconOverflowWindow") == 0 ||
            _wcsicmp(cls, L"TopLevelWindowForOverflowXamlIsland") == 0 ||
            _wcsicmp(cls, L"Progman") == 0 ||
            _wcsicmp(cls, L"WorkerW") == 0 ||
            _wcsicmp(cls, L"TaskListThumbnailWnd") == 0 ||
            _wcsicmp(cls, L"MultitaskingViewFrame") == 0) {
            return false;
        }
    }
    return true;
}

void MainWindow::UpdateTrackedExternalWindow(HWND candidate) {
    if (!IsValidExternalTargetWindow(candidate)) return;
    if (m_lastExternalHwnd != candidate) {
        m_lastExternalHwnd = candidate;
    }
    wchar_t titleBuf[256] = {};
    if (GetWindowTextW(candidate, titleBuf, static_cast<int>(std::size(titleBuf))) > 0) {
        std::wstring newTitle(titleBuf);
        if (newTitle.size() > 54) {
            newTitle = newTitle.substr(0, 53) + L"…";
        }
        m_lastExternalTitle = newTitle;
    } else {
        m_lastExternalTitle = L"Active External Application";
    }
}

HWND MainWindow::ResolveActiveTargetWindow() const {
    HWND curFg = GetForegroundWindow();
    if (IsValidExternalTargetWindow(curFg)) {
        return curFg;
    }
    if (IsValidExternalTargetWindow(m_lastExternalHwnd)) {
        return m_lastExternalHwnd;
    }
    return nullptr;
}

bool MainWindow::IsCurrentSelectedMicMuted() const {
    if (m_isDictating) {
        return m_audio.IsActiveEndpointMuted();
    }
    for (const auto& mic : m_microphones) {
        if (mic.id == m_settings.microphoneDeviceId) {
            return mic.isMuted;
        }
    }
    return !m_microphones.empty() && m_microphones.front().isMuted;
}

void MainWindow::StartDictation(bool triggeredFromStudioButton) {
    if (m_isDictating) return;

    m_micPrivacyState = AudioCapture::CheckWindowsMicrophonePrivacy();

    if (!m_engine.IsReady() || m_engineLoading) {
        m_statusBanner = m_engineLoading
            ? L"Please wait a moment — Whisper model is finishing initialization…"
            : L"No speech model loaded. Open the Models tab to download or activate a model.";
        if (m_settings.showFloatingHud) {
            m_hud.ShowHud(m_settings.hudPosX, m_settings.hudPosY);
            m_hud.SetState(HudVisualState::Listening, L"Loading speech model…");
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return;
    }

    UpdateTrackedExternalWindow(GetForegroundWindow());

    m_dictationStartedFromStudio = triggeredFromStudioButton;
    m_zeroSignalAlertShown = false;
    m_livePartialText.clear();
    m_injector.ResetSessionState();
    m_engine.BeginDictationSession(m_settings);

    std::wstring micErr;
    bool started = m_audio.Start(
        m_settings.microphoneDeviceId,
        [this](const float* samples, size_t count, float rms) {
            m_engine.FeedAudio16k(samples, count, rms);
        },
        &micErr);

    if (!started) {
        m_engine.EndDictationSession(false);
        m_statusBanner = L"Microphone Error: " + micErr;
        if (m_settings.showFloatingHud) {
            m_hud.ShowHud(m_settings.hudPosX, m_settings.hudPosY);
            m_hud.SetState(HudVisualState::SuccessFlash, L"⚠ Mic Error: Check Privacy Settings");
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return;
    }

    m_isDictating = true;
    GlobalHotkey::SetDictationActiveState(true);
    UpdateTrayIconState();

    // If user clicked Start Dictation inside Studio or System Tray and had an editor focused prior,
    // restore foreground focus right back to their editor so the cursor is live for instant typing!
    if (IsValidExternalTargetWindow(m_lastExternalHwnd) && GetForegroundWindow() == m_hwnd) {
        TextInjector::FocusExternalWindow(m_lastExternalHwnd);
    }

    if (m_settings.soundEffects) {
        WavUtils::PlayDictationChime(true);
    }

    std::wstring hudInitMsg = L"Listening… (Speak naturally)";
    if (m_micPrivacyState != MicPrivacyState::Allowed) {
        hudInitMsg = L"⚠ Enable Mic in Windows Privacy!";
        m_statusBanner = L"⚠ Windows Microphone Privacy is OFF — click 'Enable Mic Privacy' in WinDictate!";
    } else if (m_audio.IsActiveEndpointMuted()) {
        hudInitMsg = L"⚠ Mic is Muted — Click Unmute";
        m_statusBanner = L"⚠ Active microphone (" + m_audio.GetActiveDeviceName() + L") is Muted — click 'Unmute Mic'!";
    } else {
        m_statusBanner = L"Listening on " + m_audio.GetActiveDeviceName() + L" — speak naturally (Esc to cancel)";
    }

    if (m_settings.showFloatingHud) {
        m_hud.ShowHud(m_settings.hudPosX, m_settings.hudPosY);
        m_hud.SetState(HudVisualState::Listening, hudInitMsg);
    }

    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::StopDictation(bool commitAudio) {
    if (!m_isDictating) return;

    m_isDictating = false;
    GlobalHotkey::SetDictationActiveState(false);
    m_audio.Stop();
    m_engine.EndDictationSession(commitAudio);
    UpdateTrayIconState();

    if (m_settings.soundEffects && commitAudio) {
        WavUtils::PlayDictationChime(false);
    }

    if (!commitAudio) {
        m_livePartialText.clear();
        m_hud.HideHud();
        m_statusBanner = L"Dictation cancelled • Ready (" + m_engine.GetBackendDescription() + L")";
    } else if (m_engine.IsTranscribing()) {
        if (m_hud.IsVisible()) {
            m_hud.SetState(HudVisualState::Transcribing, L"Transcribing…");
        }
        m_statusBanner = L"Finalizing transcription…";
    } else {
        m_hud.HideHud();
        m_statusBanner = L"Ready • " + m_engine.GetLoadedModelName() + L" • " + m_engine.GetBackendDescription();
    }

    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::ToggleDictation(bool triggeredFromStudioButton) {
    if (m_isDictating) {
        StopDictation(true);
    } else {
        StartDictation(triggeredFromStudioButton);
    }
}

void MainWindow::PromptAndTranscribeWavFile() {
    if (!m_engine.IsReady() || m_engineLoading) {
        MessageBoxW(m_hwnd, L"Speech model is still loading or not active yet.", L"WinDictate", MB_ICONINFORMATION);
        return;
    }

    wchar_t filePath[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hwnd;
    ofn.lpstrFilter = L"WAV Audio Files (*.wav)\0*.wav\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = static_cast<DWORD>(std::size(filePath));
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    ofn.lpstrTitle = L"Select WAV Audio File to Transcribe Offline";

    if (!GetOpenFileNameW(&ofn)) {
        return;
    }

    const std::wstring chosenPath(filePath);
    const std::string lang = m_settings.language;
    const bool translate = m_settings.translateToEnglish;
    m_statusBanner = L"Transcribing file: " + fs::path(chosenPath).filename().wstring() + L"…";
    m_activeTab = Tab::Dictation;
    InvalidateRect(m_hwnd, nullptr, FALSE);

    std::thread([this, chosenPath, lang, translate]() {
        std::vector<float> pcm;
        std::wstring wavErr;
        if (!WavUtils::LoadWav16kMono(chosenPath, pcm, &wavErr)) {
            std::lock_guard<std::mutex> lk(m_resultMutex);
            m_pendingEngineStatus = L"WAV Error: " + wavErr;
            PostMessageW(m_hwnd, WM_APP_ENGINE_STATUS, 1, 0);
            return;
        }

        // Force dictation-studio capture flag so WAV result goes to History + Clipboard instead of typing blindly
        TranscriptionResult res = m_engine.TranscribeBufferSync(pcm, lang, translate, false);
        if (res.text.empty()) {
            res.text = L"[No speech detected in audio file]";
        }
        {
            std::lock_guard<std::mutex> lk(m_resultMutex);
            m_dictationStartedFromStudio = true;
            m_pendingResults.push_back(res);
        }
        PostMessageW(m_hwnd, WM_APP_TRANSCRIPTION_READY, 1 /*fromFile*/, 0);
    }).detach();
}

void MainWindow::ExportHistoryToFile() {
    if (m_history.empty()) return;

    wchar_t filePath[MAX_PATH * 2] = L"WinDictate_Transcripts.txt";
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = m_hwnd;
    ofn.lpstrFilter = L"Text Files (*.txt)\0*.txt\0";
    ofn.lpstrFile = filePath;
    ofn.nMaxFile = static_cast<DWORD>(std::size(filePath));
    ofn.lpstrDefExt = L"txt";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (!GetOpenFileNameW(&ofn) && !GetSaveFileNameW(&ofn)) {
        // Note: use GetSaveFileNameW directly below
    }
}

void MainWindow::DrawRoundedRect(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& fill,
                                 const D2D1_COLOR_F* stroke, float strokeWidth) {
    D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, radius, radius);
    m_brush->SetColor(fill);
    m_rt->FillRoundedRectangle(rr, m_brush);
    if (stroke) {
        m_brush->SetColor(*stroke);
        m_rt->DrawRoundedRectangle(rr, m_brush, strokeWidth);
    }
}

void MainWindow::DrawPillButton(int id, const D2D1_RECT_F& r, const std::wstring& label,
                                const D2D1_COLOR_F& bg, const D2D1_COLOR_F& hoverBg,
                                const D2D1_COLOR_F& textColor, bool /*bold*/,
                                const std::string& payload) {
    const bool hovered = (m_hoveredControlId == id);
    const float radius = (std::min)(10.0f, (r.bottom - r.top) * 0.5f);
    D2D1_COLOR_F border = Rgba(255, 255, 255, hovered ? 0.18f : 0.08f);
    DrawRoundedRect(r, radius, hovered ? hoverBg : bg, &border, 1.0f);

    m_brush->SetColor(textColor);
    m_rt->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), m_fmtCenterBold, r, m_brush);

    m_controls.push_back({id, r, payload});
}

void MainWindow::DrawToggleRow(int id, float x, float& y, float w,
                               const std::wstring& title, const std::wstring& subtitle, bool checked) {
    const D2D1_RECT_F card = D2D1::RectF(x, y, x + w, y + 60.0f);
    const bool hovered = (m_hoveredControlId == id);
    D2D1_COLOR_F border = Rgba(255, 255, 255, hovered ? 0.14f : 0.06f);
    DrawRoundedRect(card, 10.0f, hovered ? Rgba(30, 35, 52) : Rgba(23, 27, 40), &border, 1.0f);

    m_brush->SetColor(Rgba(241, 245, 249));
    D2D1_RECT_F titleRect = D2D1::RectF(x + 16.0f, y + 10.0f, x + w - 80.0f, y + 30.0f);
    m_rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_fmtBodyBold, titleRect, m_brush);

    m_brush->SetColor(Rgba(148, 163, 184));
    D2D1_RECT_F subRect = D2D1::RectF(x + 16.0f, y + 32.0f, x + w - 80.0f, y + 52.0f);
    m_rt->DrawTextW(subtitle.c_str(), static_cast<UINT32>(subtitle.size()), m_fmtSmall, subRect, m_brush);

    // macOS-style pill toggle switch
    const float swW = 44.0f;
    const float swH = 24.0f;
    const float swX = x + w - 18.0f - swW;
    const float swY = y + (60.0f - swH) * 0.5f;
    D2D1_RECT_F swRect = D2D1::RectF(swX, swY, swX + swW, swY + swH);
    DrawRoundedRect(swRect, 12.0f, checked ? Rgba(79, 70, 229) : Rgba(51, 65, 85));

    const float knobR = 9.0f;
    const float knobCx = checked ? (swX + swW - 12.0f) : (swX + 12.0f);
    const float knobCy = swY + swH * 0.5f;
    m_brush->SetColor(Rgba(255, 255, 255));
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), knobR, knobR), m_brush);

    m_controls.push_back({id, card, ""});
    y += 68.0f;
}

void MainWindow::Render() {
    if (!EnsureRenderTarget()) return;

    m_controls.clear();
    m_rt->BeginDraw();
    m_rt->Clear(Rgba(13, 16, 25)); // Deep obsidian slate background

    D2D1_SIZE_F sz = m_rt->GetSize();
    float curY = 0.0f;
    RenderHeader(sz.width, curY);

    switch (m_activeTab) {
    case Tab::Dictation:
        RenderDictationTab(sz.width, sz.height, curY);
        break;
    case Tab::Models:
        RenderModelsTab(sz.width, sz.height, curY);
        break;
    case Tab::Settings:
        RenderSettingsTab(sz.width, sz.height, curY);
        break;
    }

    // Bottom status bar
    D2D1_RECT_F statusBar = D2D1::RectF(0.0f, sz.height - 32.0f, sz.width, sz.height);
    m_brush->SetColor(Rgba(18, 22, 34));
    m_rt->FillRectangle(statusBar, m_brush);

    // Status indicator dot
    D2D1_COLOR_F dotColor = m_isDictating ? Rgba(244, 63, 94)
                          : (m_engine.IsReady() ? Rgba(16, 185, 129) : Rgba(245, 158, 11));
    m_brush->SetColor(dotColor);
    m_rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(20.0f, sz.height - 16.0f), 4.5f, 4.5f), m_brush);

    m_brush->SetColor(Rgba(148, 163, 184));
    D2D1_RECT_F statusTextRect = D2D1::RectF(32.0f, sz.height - 26.0f, sz.width - 20.0f, sz.height - 6.0f);
    m_rt->DrawTextW(m_statusBanner.c_str(), static_cast<UINT32>(m_statusBanner.size()),
                    m_fmtSmall, statusTextRect, m_brush);

    HRESULT hr = m_rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
    }
}

void MainWindow::RenderHeader(float width, float& curY) {
    // Top Studio Header Card
    D2D1_RECT_F hdr = D2D1::RectF(0.0f, 0.0f, width, 116.0f);
    m_brush->SetColor(Rgba(18, 22, 35));
    m_rt->FillRectangle(hdr, m_brush);

    D2D1_COLOR_F divider = Rgba(255, 255, 255, 0.07f);
    m_brush->SetColor(divider);
    m_rt->DrawLine(D2D1::Point2F(0.0f, 116.0f), D2D1::Point2F(width, 116.0f), m_brush, 1.0f);

    // App Title & Hardware Badge
    m_brush->SetColor(Rgba(248, 250, 252));
    D2D1_RECT_F titleRect = D2D1::RectF(24.0f, 16.0f, 420.0f, 46.0f);
    const std::wstring title = L"WinDictate";
    m_rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_fmtTitle, titleRect, m_brush);

    std::wstring badge = m_engine.IsReady()
        ? (m_engine.IsUsingGpu() ? L"⚡ CUDA GPU Accelerated" : L"⚡ AVX2 Native CPU")
        : L"⏳ Loading Neural Engine…";
    D2D1_RECT_F badgeRect = D2D1::RectF(158.0f, 20.0f, 345.0f, 43.0f);
    D2D1_COLOR_F badgeFill = m_engine.IsUsingGpu() ? Rgba(16, 185, 129, 0.16f) : Rgba(99, 102, 241, 0.18f);
    D2D1_COLOR_F badgeStroke = m_engine.IsUsingGpu() ? Rgba(52, 211, 153, 0.4f) : Rgba(129, 140, 248, 0.4f);
    DrawRoundedRect(badgeRect, 11.0f, badgeFill, &badgeStroke, 1.0f);
    m_brush->SetColor(m_engine.IsUsingGpu() ? Rgba(110, 231, 183) : Rgba(199, 210, 254));
    m_rt->DrawTextW(badge.c_str(), static_cast<UINT32>(badge.size()), m_fmtCenterBold, badgeRect, m_brush);

    // Action Buttons on Top-Right: Language Pill, Transcribe WAV, Start/Stop Dictation
    const float rightEdge = width - 24.0f;
    D2D1_RECT_F dictateBtn = D2D1::RectF(rightEdge - 178.0f, 16.0f, rightEdge, 52.0f);
    if (m_isDictating) {
        DrawPillButton(CTL_BTN_START_STOP, dictateBtn, L"■  Stop Dictating",
                       Rgba(225, 29, 72), Rgba(244, 63, 94), Rgba(255, 255, 255));
    } else {
        DrawPillButton(CTL_BTN_START_STOP, dictateBtn, L"●  Start Dictation",
                       Rgba(79, 70, 229), Rgba(99, 102, 241), Rgba(255, 255, 255));
    }

    D2D1_RECT_F wavBtn = D2D1::RectF(dictateBtn.left - 166.0f, 16.0f, dictateBtn.left - 10.0f, 52.0f);
    DrawPillButton(CTL_BTN_OPEN_WAV, wavBtn, L"Transcribe .WAV",
                   Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(226, 232, 240));

    std::wstring langLabel = L"🌐 " + SettingsManager::GetLanguageDisplayName(m_settings.language);
    D2D1_RECT_F langBtn = D2D1::RectF(wavBtn.left - 200.0f, 16.0f, wavBtn.left - 10.0f, 52.0f);
    DrawPillButton(CTL_BTN_CYCLE_LANG, langBtn, langLabel,
                   Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(186, 230, 253));

    // Navigation Tabs row + Live Mini Waveform on Right
    auto drawTab = [&](int ctlId, Tab tab, float x, float w, const std::wstring& label) {
        const bool active = (m_activeTab == tab);
        D2D1_RECT_F r = D2D1::RectF(x, 70.0f, x + w, 106.0f);
        DrawPillButton(ctlId, r, label,
                       active ? Rgba(79, 70, 229, 0.24f) : Rgba(255, 255, 255, 0.02f),
                       active ? Rgba(79, 70, 229, 0.34f) : Rgba(255, 255, 255, 0.08f),
                       active ? Rgba(255, 255, 255) : Rgba(148, 163, 184));
        if (active) {
            m_brush->SetColor(Rgba(99, 102, 241));
            m_rt->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + 18.0f, 103.0f, x + w - 18.0f, 106.0f), 1.5f, 1.5f), m_brush);
        }
    };

    drawTab(CTL_TAB_DICTATION, Tab::Dictation, 24.0f, 170.0f, L"Dictation & History");
    drawTab(CTL_TAB_MODELS,    Tab::Models,    204.0f, 175.0f, L"Models & GPU");
    drawTab(CTL_TAB_SETTINGS,  Tab::Settings,  389.0f, 180.0f, L"Settings & Shortcuts");

    // Live 16-bar audio meter in header
    const auto bars = m_audio.GetVisualBars();
    const bool vadOn = m_engine.IsSpeechDetected();
    const float meterStartX = rightEdge - 118.0f;
    const float meterCenterY = 88.0f;
    for (int i = 0; i < 16; ++i) {
        const float bh = std::clamp(bars[i] * 24.0f, 3.0f, 24.0f);
        const float bx = meterStartX + static_cast<float>(i) * 7.2f;
        D2D1_RECT_F br = D2D1::RectF(bx, meterCenterY - bh * 0.5f, bx + 4.2f, meterCenterY + bh * 0.5f);
        DrawRoundedRect(br, 2.0f, m_isDictating ? (vadOn ? Rgba(56, 189, 248) : Rgba(244, 63, 94)) : Rgba(51, 65, 85));
    }

    curY = 132.0f;
}

void MainWindow::RenderDictationTab(float width, float height, float startY) {
    const float padX = 24.0f;
    const float contentW = width - padX * 2.0f;
    float y = startY;

    // 0. Actionable Microphone Privacy / Mute Diagnostic Banner (shown automatically whenever OS blocks or mutes mic)
    const bool privacyBlocked = (m_micPrivacyState != MicPrivacyState::Allowed);
    const bool micMuted = IsCurrentSelectedMicMuted();
    const bool zeroSig = m_isDictating && m_audio.IsReceivingZeroSignal();

    if (privacyBlocked || micMuted || zeroSig) {
        D2D1_RECT_F warnCard = D2D1::RectF(padX, y, padX + contentW, y + 74.0f);
        D2D1_COLOR_F warnBorder = Rgba(245, 158, 11, 0.65f);
        DrawRoundedRect(warnCard, 11.0f, Rgba(54, 28, 18), &warnBorder, 1.3f);

        std::wstring warnTitle = privacyBlocked
            ? L"⚠️ Windows Microphone Privacy is Turned OFF — Windows is sending silent 0.0 audio"
            : (micMuted
                ? L"🔇 Selected Microphone is Muted in Windows Sound"
                : L"⚠️ Receiving 0.0 Signal from Microphone — Check Privacy or Hardware Mic Mute Key");
        std::wstring warnSub = privacyBlocked
            ? L"Turn ON “Microphone access” & “Let desktop apps access your microphone” in Windows Settings."
            : L"Click “Unmute Mic” or open Sound Settings to check your laptop hardware mic mute switch.";

        m_brush->SetColor(Rgba(254, 243, 199));
        m_rt->DrawTextW(warnTitle.c_str(), static_cast<UINT32>(warnTitle.size()), m_fmtBodyBold,
                        D2D1::RectF(padX + 16.0f, y + 12.0f, padX + contentW - 330.0f, y + 36.0f), m_brush);
        m_brush->SetColor(Rgba(253, 186, 116));
        m_rt->DrawTextW(warnSub.c_str(), static_cast<UINT32>(warnSub.size()), m_fmtSmall,
                        D2D1::RectF(padX + 16.0f, y + 38.0f, padX + contentW - 330.0f, y + 64.0f), m_brush);

        DrawPillButton(CTL_BTN_OPEN_MIC_PRIVACY,
                       D2D1::RectF(padX + contentW - 314.0f, y + 19.0f, padX + contentW - 146.0f, y + 55.0f),
                       L"Enable Mic Privacy", Rgba(217, 119, 6), Rgba(245, 158, 11), Rgba(255, 255, 255));
        DrawPillButton(CTL_BTN_UNMUTE_MIC,
                       D2D1::RectF(padX + contentW - 136.0f, y + 19.0f, padX + contentW - 16.0f, y + 55.0f),
                       L"Unmute Mic", Rgba(51, 65, 85), Rgba(71, 85, 105), Rgba(248, 250, 252));
        y += 86.0f;
    }

    // 1. Quick-Use macOS Dictation Banner Card + Live Cursor Target Indicator
    D2D1_RECT_F heroCard = D2D1::RectF(padX, y, padX + contentW, y + 86.0f);
    D2D1_COLOR_F heroBorder = m_isDictating ? Rgba(244, 63, 94, 0.55f) : Rgba(99, 102, 241, 0.30f);
    DrawRoundedRect(heroCard, 12.0f, m_isDictating ? Rgba(45, 20, 36) : Rgba(22, 27, 45), &heroBorder, 1.2f);

    const std::wstring targetDesc = IsValidExternalTargetWindow(m_lastExternalHwnd)
        ? (L"Cursor Target: " + m_lastExternalTitle)
        : L"Cursor Target: Click into any text box (Notepad, Browser, Word, IDE)";

    std::wstring heroTitle = m_isDictating
        ? (L"🎙️ Dictation Active  •  " + targetDesc)
        : (L"✨ Dictate Anywhere on Windows  •  " + targetDesc);
    m_brush->SetColor(Rgba(248, 250, 252));
    m_rt->DrawTextW(heroTitle.c_str(), static_cast<UINT32>(heroTitle.size()), m_fmtH2,
                    D2D1::RectF(padX + 18.0f, y + 14.0f, padX + contentW - 18.0f, y + 40.0f), m_brush);

    std::wstring heroSub = m_isDictating
        ? (m_livePartialText.empty()
            ? L"Neural Silero VAD is listening for speech pauses • Double-Tap Ctrl, Ctrl+Shift+Space, or Esc to stop"
            : (L"Live Preview:  “" + m_livePartialText + L"”"))
        : (L"Shortcut:  " + SettingsManager::GetTriggerModeDisplayName(m_settings.triggerMode));
    m_brush->SetColor(m_isDictating && !m_livePartialText.empty() ? Rgba(125, 211, 252) : Rgba(148, 163, 184));
    m_rt->DrawTextW(heroSub.c_str(), static_cast<UINT32>(heroSub.size()), m_fmtBody,
                    D2D1::RectF(padX + 18.0f, y + 46.0f, padX + contentW - 18.0f, y + 74.0f), m_brush);

    y += 100.0f;

    // 2. History Header & Bulk Actions
    m_brush->SetColor(Rgba(226, 232, 240));
    std::wstring secTitle = L"Recent Transcriptions (" + std::to_wstring(m_history.size()) + L")";
    m_rt->DrawTextW(secTitle.c_str(), static_cast<UINT32>(secTitle.size()), m_fmtH2,
                    D2D1::RectF(padX, y + 4.0f, padX + 320.0f, y + 32.0f), m_brush);

    if (!m_history.empty()) {
        float bx = padX + contentW;
        DrawPillButton(CTL_BTN_CLEAR_HISTORY, D2D1::RectF(bx - 105.0f, y, bx, y + 32.0f),
                       L"Clear All", Rgba(30, 41, 59), Rgba(127, 29, 29), Rgba(248, 113, 113));
        bx -= 115.0f;
        DrawPillButton(CTL_BTN_EXPORT_TXT, D2D1::RectF(bx - 125.0f, y, bx, y + 32.0f),
                       L"Export .TXT", Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(226, 232, 240));
        bx -= 135.0f;
        DrawPillButton(CTL_BTN_RETYPE_LATEST, D2D1::RectF(bx - 165.0f, y, bx, y + 32.0f),
                       L"Type Latest in App", Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(165, 180, 252));
        bx -= 175.0f;
        DrawPillButton(CTL_BTN_COPY_LATEST, D2D1::RectF(bx - 125.0f, y, bx, y + 32.0f),
                       L"Copy Latest", Rgba(79, 70, 229, 0.30f), Rgba(79, 70, 229, 0.50f), Rgba(224, 231, 255));
    }

    y += 42.0f;

    // 3. Scrollable History Feed
    const float listBottom = height - 42.0f;
    D2D1_RECT_F clipRect = D2D1::RectF(padX, y, padX + contentW, listBottom);
    m_rt->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (m_history.empty()) {
        D2D1_RECT_F emptyCard = D2D1::RectF(padX, y + 6.0f, padX + contentW, (std::max)(y + 160.0f, listBottom - 10.0f));
        D2D1_COLOR_F eb = Rgba(255, 255, 255, 0.05f);
        DrawRoundedRect(emptyCard, 12.0f, Rgba(19, 23, 35), &eb, 1.0f);

        std::wstring emptyMsg = L"No transcriptions yet.\n\n"
                                L"• Double-tap Right Ctrl (or press Ctrl+Shift+Space) inside any app to dictate offline\n"
                                L"• Hold Ctrl+Shift+Space for quick Push-to-Talk dictation\n"
                                L"• Or click “Transcribe .WAV” above to transcribe any recorded audio file";
        m_brush->SetColor(Rgba(148, 163, 184));
        m_rt->DrawTextW(emptyMsg.c_str(), static_cast<UINT32>(emptyMsg.size()), m_fmtBody,
                        D2D1::RectF(padX + 28.0f, y + 32.0f, padX + contentW - 28.0f, emptyCard.bottom - 20.0f), m_brush);
    } else {
        float itemY = y - m_scrollOffset;
        for (size_t i = 0; i < m_history.size(); ++i) {
            const auto& h = m_history[i];
            const size_t linesEst = 1 + (h.text.size() / 92);
            const float cardH = std::clamp(62.0f + static_cast<float>(linesEst) * 20.0f, 82.0f, 190.0f);

            if (itemY + cardH >= y && itemY <= listBottom) {
                D2D1_RECT_F card = D2D1::RectF(padX, itemY, padX + contentW, itemY + cardH);
                D2D1_COLOR_F border = (i == 0) ? Rgba(99, 102, 241, 0.35f) : Rgba(255, 255, 255, 0.06f);
                DrawRoundedRect(card, 10.0f, (i == 0) ? Rgba(24, 29, 46) : Rgba(20, 24, 37), &border, 1.0f);

                // Timestamp + telemetry meta line
                std::wstring headerLine = h.timestamp + L"   •   " + h.metaInfo;
                m_brush->SetColor(Rgba(129, 140, 248));
                m_rt->DrawTextW(headerLine.c_str(), static_cast<UINT32>(headerLine.size()), m_fmtSmall,
                                D2D1::RectF(padX + 16.0f, itemY + 10.0f, padX + contentW - 105.0f, itemY + 28.0f), m_brush);

                // Dictated text body
                m_brush->SetColor(Rgba(241, 245, 249));
                m_rt->DrawTextW(h.text.c_str(), static_cast<UINT32>(h.text.size()), m_fmtBody,
                                D2D1::RectF(padX + 16.0f, itemY + 32.0f, padX + contentW - 105.0f, itemY + cardH - 10.0f), m_brush);

                // Per-card Copy button
                D2D1_RECT_F copyBtn = D2D1::RectF(padX + contentW - 88.0f, itemY + 12.0f, padX + contentW - 14.0f, itemY + 40.0f);
                DrawPillButton(CTL_BTN_COPY_HISTORY_BASE + static_cast<int>(i), copyBtn, L"Copy",
                               Rgba(35, 43, 64), Rgba(55, 68, 99), Rgba(203, 213, 225));
            }
            itemY += cardH + 10.0f;
        }
    }

    m_rt->PopAxisAlignedClip();
}

void MainWindow::RenderModelsTab(float width, float /*height*/, float startY) {
    const float padX = 24.0f;
    const float contentW = width - padX * 2.0f;
    float y = startY;

    // 1. Hardware Compute Backend Card
    D2D1_RECT_F gpuCard = D2D1::RectF(padX, y, padX + contentW, y + 84.0f);
    D2D1_COLOR_F gpuBorder = Rgba(56, 189, 248, 0.28f);
    DrawRoundedRect(gpuCard, 12.0f, Rgba(21, 27, 43), &gpuBorder, 1.0f);

    std::wstring hwTitle = L"Hardware Inference Backend:  " + m_engine.GetBackendDescription();
    m_brush->SetColor(Rgba(248, 250, 252));
    m_rt->DrawTextW(hwTitle.c_str(), static_cast<UINT32>(hwTitle.size()), m_fmtH2,
                    D2D1::RectF(padX + 18.0f, y + 14.0f, padX + contentW - 230.0f, y + 40.0f), m_brush);

    std::wstring hwSub = (m_settings.computeBackend == BackendPreference::AutoGpuPreferred)
        ? L"Mode: Auto (NVIDIA CUDA GPU preferred with seamless fallback to Visual Studio source-built AVX2 CPU engine)"
        : L"Mode: CPU Only (Running 100% on native Visual Studio source-compiled AVX2 + FMA + OpenMP C++ engine)";
    m_brush->SetColor(Rgba(148, 163, 184));
    m_rt->DrawTextW(hwSub.c_str(), static_cast<UINT32>(hwSub.size()), m_fmtSmall,
                    D2D1::RectF(padX + 18.0f, y + 46.0f, padX + contentW - 230.0f, y + 72.0f), m_brush);

    std::wstring switchLabel = (m_settings.computeBackend == BackendPreference::AutoGpuPreferred)
        ? L"Switch to CPU Only"
        : L"Enable CUDA GPU";
    DrawPillButton(CTL_BTN_TOGGLE_BACKEND,
                   D2D1::RectF(padX + contentW - 196.0f, y + 22.0f, padX + contentW - 18.0f, y + 60.0f),
                   switchLabel, Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(186, 230, 253));

    y += 102.0f;

    m_brush->SetColor(Rgba(226, 232, 240));
    const std::wstring catHdr = L"Offline Whisper Speech Models (Stored locally in models\\ folder)";
    m_rt->DrawTextW(catHdr.c_str(), static_cast<UINT32>(catHdr.size()), m_fmtH2,
                    D2D1::RectF(padX, y, padX + contentW, y + 28.0f), m_brush);
    y += 36.0f;

    // 2. Curated Model Cards
    const auto& catalog = ModelManager::GetCatalog();
    const bool isDl = m_models.IsDownloading();
    const std::string dlId = m_models.GetDownloadingModelId();
    const int dlPct = m_models.GetDownloadProgressPercent();

    for (size_t i = 0; i < catalog.size(); ++i) {
        const auto& m = catalog[i];
        const bool isActive = (m.id == m_settings.activeModelId) && ModelManager::IsModelDownloaded(m.id);
        const bool isDownloaded = ModelManager::IsModelDownloaded(m.id);
        const bool isThisDownloading = isDl && (dlId == m.id);

        D2D1_RECT_F card = D2D1::RectF(padX, y, padX + contentW, y + 84.0f);
        D2D1_COLOR_F border = isActive ? Rgba(16, 185, 129, 0.50f) : Rgba(255, 255, 255, 0.07f);
        DrawRoundedRect(card, 11.0f, isActive ? Rgba(20, 33, 38) : Rgba(21, 25, 38), &border, 1.2f);

        std::wstring titleLine = m.title + L"   (" + m.sizeLabel + L")";
        m_brush->SetColor(Rgba(248, 250, 252));
        m_rt->DrawTextW(titleLine.c_str(), static_cast<UINT32>(titleLine.size()), m_fmtBodyBold,
                        D2D1::RectF(padX + 18.0f, y + 14.0f, padX + contentW - 210.0f, y + 38.0f), m_brush);

        m_brush->SetColor(Rgba(148, 163, 184));
        m_rt->DrawTextW(m.subtitle.c_str(), static_cast<UINT32>(m.subtitle.size()), m_fmtSmall,
                        D2D1::RectF(padX + 18.0f, y + 42.0f, padX + contentW - 210.0f, y + 70.0f), m_brush);

        D2D1_RECT_F actionRect = D2D1::RectF(padX + contentW - 178.0f, y + 23.0f, padX + contentW - 18.0f, y + 61.0f);
        if (isThisDownloading) {
            std::wstring cancelLbl = L"Cancel (" + std::to_wstring(dlPct) + L"%)";
            DrawPillButton(CTL_BTN_MODEL_CANCEL, actionRect, cancelLbl,
                           Rgba(127, 29, 29), Rgba(185, 28, 28), Rgba(254, 226, 226));

            // Progress bar along bottom of card
            D2D1_RECT_F progBg = D2D1::RectF(padX + 18.0f, y + 72.0f, padX + contentW - 200.0f, y + 77.0f);
            DrawRoundedRect(progBg, 2.5f, Rgba(51, 65, 85));
            const float fillW = (progBg.right - progBg.left) * (static_cast<float>(dlPct) / 100.0f);
            DrawRoundedRect(D2D1::RectF(progBg.left, progBg.top, progBg.left + fillW, progBg.bottom),
                            2.5f, Rgba(56, 189, 248));
        } else if (isActive) {
            DrawRoundedRect(actionRect, 10.0f, Rgba(16, 185, 129, 0.22f));
            m_brush->SetColor(Rgba(110, 231, 183));
            const std::wstring actTxt = L"✓ Active Model";
            m_rt->DrawTextW(actTxt.c_str(), static_cast<UINT32>(actTxt.size()), m_fmtCenterBold, actionRect, m_brush);
        } else if (isDownloaded) {
            DrawPillButton(CTL_BTN_MODEL_ACTIVATE + static_cast<int>(i), actionRect, L"Activate Model",
                           Rgba(79, 70, 229), Rgba(99, 102, 241), Rgba(255, 255, 255), true, m.id);
        } else {
            DrawPillButton(CTL_BTN_MODEL_DOWNLOAD + static_cast<int>(i), actionRect, L"Download (" + m.sizeLabel + L")",
                           Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(186, 230, 253), true, m.id);
        }

        y += 94.0f;
    }
}

void MainWindow::RenderSettingsTab(float width, float /*height*/, float startY) {
    const float padX = 24.0f;
    const float contentW = width - padX * 2.0f;
    const float colGap = 18.0f;
    const float colW = (contentW - colGap) * 0.5f;

    // Left Column: Hardware & Trigger Selectors
    float leftY = startY;

    auto drawSelectorCard = [&](int ctlId, float& cy, const std::wstring& label, const std::wstring& value, const std::wstring& btnText) {
        D2D1_RECT_F card = D2D1::RectF(padX, cy, padX + colW, cy + 78.0f);
        D2D1_COLOR_F border = Rgba(255, 255, 255, 0.06f);
        DrawRoundedRect(card, 10.0f, Rgba(22, 26, 39), &border, 1.0f);

        m_brush->SetColor(Rgba(148, 163, 184));
        m_rt->DrawTextW(label.c_str(), static_cast<UINT32>(label.size()), m_fmtSmall,
                        D2D1::RectF(padX + 16.0f, cy + 10.0f, padX + colW - 110.0f, cy + 28.0f), m_brush);

        m_brush->SetColor(Rgba(241, 245, 249));
        m_rt->DrawTextW(value.c_str(), static_cast<UINT32>(value.size()), m_fmtBodyBold,
                        D2D1::RectF(padX + 16.0f, cy + 32.0f, padX + colW - 112.0f, cy + 70.0f), m_brush);

        DrawPillButton(ctlId, D2D1::RectF(padX + colW - 98.0f, cy + 22.0f, padX + colW - 14.0f, cy + 56.0f),
                       btnText, Rgba(35, 43, 64), Rgba(55, 68, 99), Rgba(199, 210, 254));
        cy += 88.0f;
    };

    // Find current mic display name
    std::wstring micName = L"System Default Microphone";
    for (const auto& mic : m_microphones) {
        if (mic.id == m_settings.microphoneDeviceId) {
            micName = mic.name;
            break;
        }
    }
    drawSelectorCard(CTL_BTN_CYCLE_MIC, leftY, L"MICROPHONE INPUT DEVICE", micName, L"Change");
    drawSelectorCard(CTL_BTN_CYCLE_TRIGGER, leftY, L"GLOBAL DICTATION SHORTCUT",
                     SettingsManager::GetTriggerModeDisplayName(m_settings.triggerMode), L"Change");

    std::wstring injName = (m_settings.injectionMode == InjectionMode::DirectUnicode)
        ? L"Direct Unicode Keystrokes (Zero clipboard touch)"
        : L"Fast Clipboard Paste (Auto save & restore)";
    drawSelectorCard(CTL_BTN_CYCLE_INJECT, leftY, L"TEXT INJECTION ENGINE", injName, L"Change");

    std::wstring pauseName = std::to_wstring(m_settings.pauseDurationMs) + L" ms natural speech pause";
    drawSelectorCard(CTL_BTN_CYCLE_PAUSE_MS, leftY, L"SILERO VAD AUTO-COMMIT PAUSE", pauseName, L"Adjust");

    // Reset HUD Position + Refresh Mics + Unmute + Mic Privacy quick actions
    DrawPillButton(CTL_BTN_REFRESH_MICS, D2D1::RectF(padX, leftY, padX + colW * 0.48f, leftY + 36.0f),
                   L"Refresh Microphones", Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(226, 232, 240));
    DrawPillButton(CTL_BTN_UNMUTE_MIC, D2D1::RectF(padX + colW * 0.52f, leftY, padX + colW, leftY + 36.0f),
                   L"Unmute Selected Mic", Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(110, 231, 183));
    leftY += 44.0f;
    DrawPillButton(CTL_BTN_OPEN_MIC_PRIVACY, D2D1::RectF(padX, leftY, padX + colW * 0.48f, leftY + 36.0f),
                   L"Windows Mic Privacy", Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(253, 186, 116));
    DrawPillButton(CTL_BTN_RESET_HUD_POS, D2D1::RectF(padX + colW * 0.52f, leftY, padX + colW, leftY + 36.0f),
                   L"Reset HUD Pill Position", Rgba(30, 41, 59), Rgba(51, 65, 85), Rgba(226, 232, 240));

    // Right Column: Smart Dictation Toggles
    const float rightX = padX + colW + colGap;
    float rightY = startY;

    DrawToggleRow(CTL_TOGGLE_AUTOCOMMIT, rightX, rightY, colW,
                  L"Hands-Free Pause Auto-Typing",
                  L"Automatically types each sentence when you pause speaking",
                  m_settings.autoCommitOnPause);

    DrawToggleRow(CTL_TOGGLE_VOICECMD, rightX, rightY, colW,
                  L"Voice Editing & Formatting Commands",
                  L"Say “new line”, “new paragraph”, or “scratch that”",
                  m_settings.voiceCommands);

    DrawToggleRow(CTL_TOGGLE_HUD, rightX, rightY, colW,
                  L"Floating macOS-Style Microphone Pill",
                  L"Translucent waveform HUD that never steals editor focus",
                  m_settings.showFloatingHud);

    DrawToggleRow(CTL_TOGGLE_CHIME, rightX, rightY, colW,
                  L"Subtle Audio Start / Stop Chimes",
                  L"Gentle glass acoustic cue when dictation starts or finishes",
                  m_settings.soundEffects);

    DrawToggleRow(CTL_TOGGLE_TRANSLATE, rightX, rightY, colW,
                  L"Translate Speech to English",
                  L"Automatically translate non-English speech directly into English",
                  m_settings.translateToEnglish);

    DrawToggleRow(CTL_TOGGLE_TRAY, rightX, rightY, colW,
                  L"Minimize to System Tray on Close",
                  L"Keep global dictation shortcuts active in the background",
                  m_settings.minimizeToTray);
}

void MainWindow::OnControlClicked(int id, const std::string& payload) {
    if (id == CTL_BTN_START_STOP) {
        ToggleDictation(true);
    } else if (id == CTL_BTN_OPEN_WAV) {
        PromptAndTranscribeWavFile();
    } else if (id == CTL_BTN_CYCLE_LANG) {
        const auto& langs = SettingsManager::GetSupportedLanguages();
        size_t idx = 0;
        for (size_t i = 0; i < langs.size(); ++i) {
            if (m_settings.language == langs[i].code) {
                idx = (i + 1) % langs.size();
                break;
            }
        }
        m_settings.language = langs[idx].code;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_TAB_DICTATION) {
        m_activeTab = Tab::Dictation;
    } else if (id == CTL_TAB_MODELS) {
        m_activeTab = Tab::Models;
    } else if (id == CTL_TAB_SETTINGS) {
        m_activeTab = Tab::Settings;
    } else if (id == CTL_BTN_COPY_LATEST && !m_history.empty()) {
        TextInjector::CopyToClipboard(m_hwnd, m_history.front().text);
        m_statusBanner = L"✓ Copied latest transcription to clipboard.";
    } else if (id == CTL_BTN_RETYPE_LATEST && !m_history.empty()) {
        HWND target = ResolveActiveTargetWindow();
        if (target) {
            m_injector.ResetSessionState();
            InjectStatus st = m_injector.InjectText(m_history.front().text, m_settings.injectionMode, false, target);
            if (st == InjectStatus::Success) {
                m_statusBanner = L"✓ Typed latest transcription into " + m_lastExternalTitle + L".";
            } else {
                TextInjector::CopyToClipboard(m_hwnd, m_history.front().text);
                m_statusBanner = L"⚠ Target window is running as Admin — copied to clipboard (press Ctrl+V).";
            }
        } else {
            TextInjector::CopyToClipboard(m_hwnd, m_history.front().text);
            m_statusBanner = L"Copied to clipboard (focus an external editor window first to use auto-typing).";
        }
    } else if (id == CTL_BTN_EXPORT_TXT && !m_history.empty()) {
        wchar_t filePath[MAX_PATH * 2] = L"WinDictate_Transcripts.txt";
        OPENFILENAMEW ofn = {};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = m_hwnd;
        ofn.lpstrFilter = L"Text Document (*.txt)\0*.txt\0";
        ofn.lpstrFile = filePath;
        ofn.nMaxFile = static_cast<DWORD>(std::size(filePath));
        ofn.lpstrDefExt = L"txt";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetSaveFileNameW(&ofn)) {
            std::ofstream out(fs::path(filePath), std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                for (const auto& h : m_history) {
                    out << "[" << SettingsManager::WideToUtf8(h.timestamp) << " | "
                        << SettingsManager::WideToUtf8(h.metaInfo) << "]\r\n"
                        << SettingsManager::WideToUtf8(h.text) << "\r\n\r\n";
                }
                m_statusBanner = L"✓ Exported transcription history to " + fs::path(filePath).filename().wstring();
            }
        }
    } else if (id == CTL_BTN_CLEAR_HISTORY) {
        m_history.clear();
        m_scrollOffset = 0.0f;
    } else if (id >= CTL_BTN_COPY_HISTORY_BASE && id < CTL_BTN_COPY_HISTORY_BASE + 500) {
        size_t idx = static_cast<size_t>(id - CTL_BTN_COPY_HISTORY_BASE);
        if (idx < m_history.size()) {
            TextInjector::CopyToClipboard(m_hwnd, m_history[idx].text);
            m_statusBanner = L"✓ Copied transcription #" + std::to_wstring(idx + 1) + L" to clipboard.";
        }
    } else if (id == CTL_BTN_TOGGLE_BACKEND) {
        m_settings.computeBackend = (m_settings.computeBackend == BackendPreference::AutoGpuPreferred)
            ? BackendPreference::CpuOnly
            : BackendPreference::AutoGpuPreferred;
        SettingsManager::Save(m_settings);
        LoadEngineAsync(m_settings.activeModelId, m_settings.computeBackend);
    } else if (id >= CTL_BTN_MODEL_ACTIVATE && id < CTL_BTN_MODEL_ACTIVATE + 50 && !payload.empty()) {
        m_settings.activeModelId = payload;
        SettingsManager::Save(m_settings);
        LoadEngineAsync(m_settings.activeModelId, m_settings.computeBackend);
    } else if (id >= CTL_BTN_MODEL_DOWNLOAD && id < CTL_BTN_MODEL_DOWNLOAD + 50 && !payload.empty()) {
        if (m_models.StartDownloadAsync(payload, m_hwnd)) {
            m_statusBanner = L"Downloading model '" + SettingsManager::Utf8ToWide(payload) + L"' from HuggingFace…";
        }
    } else if (id == CTL_BTN_MODEL_CANCEL) {
        m_models.CancelDownload();
        m_statusBanner = L"Model download cancelled.";
    } else if (id == CTL_BTN_CYCLE_MIC) {
        if (m_microphones.empty()) m_microphones = AudioCapture::EnumerateMicrophones();
        size_t idx = 0;
        for (size_t i = 0; i < m_microphones.size(); ++i) {
            if (m_microphones[i].id == m_settings.microphoneDeviceId) {
                idx = (i + 1) % m_microphones.size();
                break;
            }
        }
        m_settings.microphoneDeviceId = m_microphones[idx].id;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_BTN_REFRESH_MICS) {
        m_microphones = AudioCapture::EnumerateMicrophones();
        m_statusBanner = L"✓ Found " + std::to_wstring(m_microphones.size() - 1) + L" active WASAPI microphone device(s).";
    } else if (id == CTL_BTN_CYCLE_TRIGGER) {
        int next = (static_cast<int>(m_settings.triggerMode) + 1) % 4;
        m_settings.triggerMode = static_cast<TriggerMode>(next);
        GlobalHotkey::SetTriggerMode(m_settings.triggerMode);
        SettingsManager::Save(m_settings);
    } else if (id == CTL_BTN_CYCLE_INJECT) {
        m_settings.injectionMode = (m_settings.injectionMode == InjectionMode::DirectUnicode)
            ? InjectionMode::ClipboardPaste
            : InjectionMode::DirectUnicode;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_BTN_CYCLE_PAUSE_MS) {
        static const int presets[] = {750, 1050, 1400, 1900};
        int nextVal = 1050;
        for (size_t i = 0; i < std::size(presets); ++i) {
            if (m_settings.pauseDurationMs <= presets[i]) {
                nextVal = presets[(i + 1) % std::size(presets)];
                break;
            }
        }
        m_settings.pauseDurationMs = nextVal;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_BTN_RESET_HUD_POS) {
        m_settings.hudPosX = -1;
        m_settings.hudPosY = -1;
        SettingsManager::Save(m_settings);
        m_statusBanner = L"✓ Floating HUD pill position reset to center-bottom of active monitor.";
    } else if (id == CTL_BTN_OPEN_MIC_PRIVACY) {
        ShellExecuteW(nullptr, L"open", L"ms-settings:privacy-microphone", nullptr, nullptr, SW_SHOWNORMAL);
        m_statusBanner = L"Opened Windows Microphone Privacy Settings — turn ON Microphone access for desktop apps.";
    } else if (id == CTL_BTN_UNMUTE_MIC) {
        bool ok = AudioCapture::UnmuteMicrophoneEndpoint(m_settings.microphoneDeviceId);
        m_microphones = AudioCapture::EnumerateMicrophones();
        if (m_isDictating) {
            StopDictation(false);
            StartDictation(false);
        }
        m_statusBanner = ok
            ? L"✓ Unmuted microphone endpoint in Windows Sound."
            : L"Could not unmute endpoint automatically — opening Windows Sound Settings…";
        if (!ok) {
            ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
        }
    } else if (id == CTL_BTN_OPEN_SOUND_CPL) {
        ShellExecuteW(nullptr, L"open", L"ms-settings:sound", nullptr, nullptr, SW_SHOWNORMAL);
    } else if (id == CTL_TOGGLE_AUTOCOMMIT) {
        m_settings.autoCommitOnPause = !m_settings.autoCommitOnPause;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_TOGGLE_VOICECMD) {
        m_settings.voiceCommands = !m_settings.voiceCommands;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_TOGGLE_HUD) {
        m_settings.showFloatingHud = !m_settings.showFloatingHud;
        if (!m_settings.showFloatingHud) m_hud.HideHud();
        else if (m_isDictating) m_hud.ShowHud(m_settings.hudPosX, m_settings.hudPosY);
        SettingsManager::Save(m_settings);
    } else if (id == CTL_TOGGLE_CHIME) {
        m_settings.soundEffects = !m_settings.soundEffects;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_TOGGLE_TRANSLATE) {
        m_settings.translateToEnglish = !m_settings.translateToEnglish;
        SettingsManager::Save(m_settings);
    } else if (id == CTL_TOGGLE_TRAY) {
        m_settings.minimizeToTray = !m_settings.minimizeToTray;
        SettingsManager::Save(m_settings);
    }

    InvalidateRect(m_hwnd, nullptr, FALSE);
}

void MainWindow::InitTrayIcon() {
    m_nid = {};
    m_nid.cbSize = sizeof(m_nid);
    m_nid.hWnd = m_hwnd;
    m_nid.uID = 1;
    m_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    m_nid.uCallbackMessage = WM_APP_TRAY_CALLBACK;
    m_nid.hIcon = m_isDictating ? m_iconRecording : m_iconIdle;
    wcscpy_s(m_nid.szTip, L"WinDictate — Offline Neural Dictation (Double-Tap Right Ctrl)");

    m_trayAdded = (Shell_NotifyIconW(NIM_ADD, &m_nid) != FALSE);
}

void MainWindow::UpdateTrayIconState() {
    if (!m_trayAdded) return;
    m_nid.hIcon = m_isDictating ? m_iconRecording : m_iconIdle;
    wcscpy_s(m_nid.szTip, m_isDictating
        ? L"WinDictate — Actively Listening…"
        : L"WinDictate — Ready (Double-Tap Right Ctrl or Ctrl+Shift+Space)");
    Shell_NotifyIconW(NIM_MODIFY, &m_nid);
}

void MainWindow::RemoveTrayIcon() {
    if (m_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &m_nid);
        m_trayAdded = false;
    }
}

void MainWindow::ShowTrayContextMenu() {
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return;

    AppendMenuW(hMenu, MF_STRING, ID_TRAY_TOGGLE_DICTATE,
                m_isDictating ? L"Stop Dictation" : L"Start Dictation  (Double-Tap Right Ctrl)");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_OPEN_STUDIO, L"Open WinDictate Studio");
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_TRANSCRIBE_FILE, L"Transcribe Audio File (.wav)...");
    AppendMenuW(hMenu, MF_STRING | (m_settings.showFloatingHud ? MF_CHECKED : 0),
                ID_TRAY_TOGGLE_HUD, L"Show Floating macOS Pill HUD");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT, L"Exit WinDictate");

    POINT pt = {};
    GetCursorPos(&pt);
    SetForegroundWindow(m_hwnd);
    TrackPopupMenu(hMenu, TPM_BOTTOMALIGN | TPM_LEFTALIGN | TPM_RIGHTBUTTON, pt.x, pt.y, 0, m_hwnd, nullptr);
    PostMessageW(m_hwnd, WM_NULL, 0, 0);
    DestroyMenu(hMenu);
}

LRESULT CALLBACK MainWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    MainWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<MainWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<MainWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT MainWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    if (m_taskbarCreatedMsg != 0 && msg == m_taskbarCreatedMsg) {
        m_trayAdded = false;
        InitTrayIcon();
        return 0;
    }

    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(m_hwnd, &ps);
        Render();
        EndPaint(m_hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_SIZE:
        if (m_rt) {
            m_rt->Resize(D2D1::SizeU(LOWORD(lParam), HIWORD(lParam)));
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const float scale = static_cast<float>(m_dpi) / 96.0f;
        mmi->ptMinTrackSize.x = static_cast<LONG>(840.0f * scale);
        mmi->ptMinTrackSize.y = static_cast<LONG>(580.0f * scale);
        return 0;
    }

    case WM_DPICHANGED: {
        m_dpi = HIWORD(wParam);
        if (m_rt) {
            m_rt->SetDpi(static_cast<float>(m_dpi), static_cast<float>(m_dpi));
        }
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        SetWindowPos(m_hwnd, nullptr, suggested->left, suggested->top,
                     suggested->right - suggested->left, suggested->bottom - suggested->top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_TIMER:
        if (wParam == kUiRefreshTimerId) {
            UpdateTrackedExternalWindow(GetForegroundWindow());

            // Refresh OS microphone privacy status roughly once per second (every 30 ticks)
            if (++m_healthTickCounter >= 30) {
                m_healthTickCounter = 0;
                const MicPrivacyState prevPriv = m_micPrivacyState;
                m_micPrivacyState = AudioCapture::CheckWindowsMicrophonePrivacy();
                if (prevPriv != m_micPrivacyState && IsWindowVisible(m_hwnd) && !IsIconic(m_hwnd)) {
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                }
            }

            if (m_isDictating) {
                if (m_hud.IsVisible()) {
                    m_hud.UpdateWaveform(m_audio.GetVisualBars(), m_engine.IsSpeechDetected());
                }
                if (!m_zeroSignalAlertShown && m_audio.IsReceivingZeroSignal()) {
                    m_zeroSignalAlertShown = true;
                    if (m_micPrivacyState != MicPrivacyState::Allowed) {
                        m_statusBanner = L"⚠ Windows Microphone Privacy is OFF — open WinDictate & click 'Enable Mic Privacy'!";
                        if (m_hud.IsVisible()) {
                            m_hud.SetState(HudVisualState::Listening, L"⚠ Enable Mic in Windows Privacy!");
                        }
                    } else {
                        m_statusBanner = L"⚠ Zero audio from " + m_audio.GetActiveDeviceName() + L" — check hardware Mic Mute key!";
                        if (m_hud.IsVisible()) {
                            m_hud.SetState(HudVisualState::Listening, L"⚠ Mic Muted — Check Mic/Privacy");
                        }
                    }
                }
                if (IsWindowVisible(m_hwnd) && !IsIconic(m_hwnd)) {
                    InvalidateRect(m_hwnd, nullptr, FALSE);
                }
            }
        }
        return 0;

    case WM_MOUSEMOVE: {
        m_mouseDip = D2D1::Point2F(PixelsToDips(GET_X_LPARAM(lParam)), PixelsToDips(GET_Y_LPARAM(lParam)));
        int newHover = 0;
        for (const auto& c : m_controls) {
            if (m_mouseDip.x >= c.rect.left && m_mouseDip.x <= c.rect.right &&
                m_mouseDip.y >= c.rect.top && m_mouseDip.y <= c.rect.bottom) {
                newHover = c.id;
                break;
            }
        }
        if (newHover != m_hoveredControlId) {
            m_hoveredControlId = newHover;
            SetCursor(LoadCursorW(nullptr, newHover != 0 ? IDC_HAND : IDC_ARROW));
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, m_hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        if (m_hoveredControlId != 0) {
            m_hoveredControlId = 0;
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_LBUTTONUP: {
        D2D1_POINT_2F pt = D2D1::Point2F(PixelsToDips(GET_X_LPARAM(lParam)), PixelsToDips(GET_Y_LPARAM(lParam)));
        for (const auto& c : m_controls) {
            if (pt.x >= c.rect.left && pt.x <= c.rect.right &&
                pt.y >= c.rect.top && pt.y <= c.rect.bottom) {
                OnControlClicked(c.id, c.payload);
                break;
            }
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (m_activeTab == Tab::Dictation && !m_history.empty()) {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            m_scrollOffset = (std::max)(0.0f, m_scrollOffset - static_cast<float>(delta) * 0.45f);
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_APP_HOTKEY_EVENT: {
        const auto ev = static_cast<HotkeyEvent>(wParam);
        if (ev == HotkeyEvent::ToggleDictation) {
            ToggleDictation(false);
        } else if (ev == HotkeyEvent::StartPushToTalk) {
            StartDictation(false);
        } else if (ev == HotkeyEvent::StopPushToTalk) {
            StopDictation(true);
        } else if (ev == HotkeyEvent::CancelDictation) {
            StopDictation(false);
        }
        return 0;
    }

    case WM_APP_HUD_ACTION: {
        const auto act = static_cast<HudUserAction>(wParam);
        if (act == HudUserAction::StopAndCommit) {
            StopDictation(true);
        } else if (act == HudUserAction::Cancel) {
            StopDictation(false);
        } else if (act == HudUserAction::PositionMoved) {
            m_hud.GetPosition(m_settings.hudPosX, m_settings.hudPosY);
            SettingsManager::Save(m_settings);
        }
        return 0;
    }

    case WM_APP_PARTIAL_PREVIEW: {
        std::wstring partial;
        {
            std::lock_guard<std::mutex> lk(m_resultMutex);
            partial = m_pendingPartial;
        }
        if (m_isDictating && !partial.empty()) {
            m_livePartialText = partial;
            if (m_hud.IsVisible()) {
                m_hud.SetState(HudVisualState::SpeechDetected, partial);
            }
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
        return 0;
    }

    case WM_APP_TRANSCRIPTION_READY: {
        const bool fromWavFile = (wParam == 1);
        std::deque<TranscriptionResult> batch;
        {
            std::lock_guard<std::mutex> lk(m_resultMutex);
            batch.swap(m_pendingResults);
        }

        for (const auto& res : batch) {
            m_livePartialText.clear();

            if (res.command == VoiceCommandType::ScratchLastUtterance) {
                HWND targetHwnd = ResolveActiveTargetWindow();
                if (targetHwnd) {
                    m_injector.UndoLastUtterance(targetHwnd);
                }
                if (!m_history.empty()) m_history.pop_front();
                m_statusBanner = L"↶ Undid last dictated phrase (“scratch that”).";
                if (m_isDictating && m_hud.IsVisible()) {
                    m_hud.SetState(HudVisualState::Listening, L"↶ Undid last phrase");
                }
                continue;
            }

            if (res.text.empty()) continue;

            // Inject directly into the active cursor window (automatically restoring focus to the tracked editor
            // even if the user clicked Start/Stop inside WinDictate Studio or System Tray!)
            InjectStatus injectResult = InjectStatus::NoTargetWindow;
            if (!fromWavFile) {
                HWND targetHwnd = ResolveActiveTargetWindow();
                if (targetHwnd) {
                    injectResult = m_injector.InjectText(res.text, m_settings.injectionMode, true, targetHwnd);
                }
                if (injectResult != InjectStatus::Success) {
                    // Always copy to clipboard as an instant fallback so dictated words are never lost
                    TextInjector::CopyToClipboard(m_hwnd, res.text);
                }
            } else {
                TextInjector::CopyToClipboard(m_hwnd, res.text);
            }

            // Build clean telemetry summary
            const double speedup = (res.inferenceMs > 1.0)
                ? ((res.audioDurationSec * 1000.0) / res.inferenceMs)
                : 0.0;
            std::wostringstream meta;
            meta << static_cast<int>(std::round(res.inferenceMs)) << L" ms  •  "
                 << std::fixed << std::setprecision(1) << speedup << L"x realtime  •  "
                 << (res.detectedLang.empty() ? L"en" : SettingsManager::Utf8ToWide(res.detectedLang))
                 << L"  •  " << (res.usedGpu ? L"CUDA GPU" : L"AVX2 CPU");

            std::wstring displayEntry = res.text;
            if (displayEntry == L"\n") displayEntry = L"↵ [New Line]";
            else if (displayEntry == L"\n\n") displayEntry = L"↵↵ [New Paragraph]";

            m_history.push_front({FormatNowTimestamp(), displayEntry, meta.str()});
            if (m_history.size() > 100) m_history.pop_back();

            if (fromWavFile) {
                m_statusBanner = L"✓ File transcribed & copied to clipboard (" + meta.str() + L")";
            } else if (injectResult == InjectStatus::Success) {
                m_statusBanner = L"✓ Typed into " + m_lastExternalTitle + L" (" + meta.str() + L")";
            } else if (injectResult == InjectStatus::BlockedByAdminWindow) {
                m_statusBanner = L"⚠ Target app is running as Admin — copied to clipboard, press Ctrl+V (" + meta.str() + L")";
            } else {
                m_statusBanner = L"✓ Copied to clipboard — click into any editor window to auto-type (" + meta.str() + L")";
            }

            const std::wstring hudDonePrefix = (injectResult == InjectStatus::BlockedByAdminWindow)
                ? L"📋 Copied (Admin app — Ctrl+V): "
                : ((injectResult == InjectStatus::Success) ? L"✓ " : L"📋 Copied: ");

            if (m_isDictating) {
                if (m_hud.IsVisible()) {
                    m_hud.SetState(HudVisualState::Listening, hudDonePrefix + displayEntry);
                }
            } else {
                if (m_hud.IsVisible()) {
                    m_hud.SetState(
                        HudVisualState::SuccessFlash,
                        (injectResult == InjectStatus::Success)
                            ? (L"✓ Typed (" + std::to_wstring(static_cast<int>(std::round(res.inferenceMs))) + L" ms)")
                            : L"📋 Copied to Clipboard (Ctrl+V)");
                }
            }
        }

        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_APP_ENGINE_STATUS: {
        m_engineLoading = false;
        {
            std::lock_guard<std::mutex> lk(m_resultMutex);
            m_statusBanner = m_pendingEngineStatus;
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_APP_MODEL_DL_PROGRESS:
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;

    case WM_APP_MODEL_DL_DONE: {
        const bool ok = (wParam == 1);
        const std::string dlId = m_models.GetDownloadingModelId();
        if (ok && !dlId.empty()) {
            m_settings.activeModelId = dlId;
            SettingsManager::Save(m_settings);
            LoadEngineAsync(dlId, m_settings.computeBackend);
        } else {
            m_statusBanner = L"Model download did not complete.";
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_APP_SHOW_STUDIO:
        ShowWindow(m_hwnd, SW_RESTORE);
        SetForegroundWindow(m_hwnd);
        return 0;

    case WM_APP_TRAY_CALLBACK:
        if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) {
            ShowWindow(m_hwnd, SW_RESTORE);
            SetForegroundWindow(m_hwnd);
        } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
            ShowTrayContextMenu();
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case ID_TRAY_TOGGLE_DICTATE:
            ToggleDictation(false);
            break;
        case ID_TRAY_OPEN_STUDIO:
            ShowWindow(m_hwnd, SW_RESTORE);
            SetForegroundWindow(m_hwnd);
            break;
        case ID_TRAY_TRANSCRIBE_FILE:
            ShowWindow(m_hwnd, SW_RESTORE);
            SetForegroundWindow(m_hwnd);
            PromptAndTranscribeWavFile();
            break;
        case ID_TRAY_TOGGLE_HUD:
            m_settings.showFloatingHud = !m_settings.showFloatingHud;
            if (!m_settings.showFloatingHud) m_hud.HideHud();
            else if (m_isDictating) m_hud.ShowHud(m_settings.hudPosX, m_settings.hudPosY);
            SettingsManager::Save(m_settings);
            InvalidateRect(m_hwnd, nullptr, FALSE);
            break;
        case ID_TRAY_EXIT:
            DestroyWindow(m_hwnd);
            break;
        }
        return 0;

    case WM_CLOSE:
        if (m_settings.minimizeToTray && m_trayAdded) {
            ShowWindow(m_hwnd, SW_HIDE);
            return 0;
        }
        DestroyWindow(m_hwnd);
        return 0;

    case WM_DESTROY:
        KillTimer(m_hwnd, kUiRefreshTimerId);
        if (m_fgWinEventHook) {
            UnhookWinEvent(m_fgWinEventHook);
            m_fgWinEventHook = nullptr;
        }
        GlobalHotkey::Uninstall();
        RemoveTrayIcon();
        m_hud.Destroy();
        m_audio.Stop();
        PostQuitMessage(0);
        return 0;
    }

    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

} // namespace wd
