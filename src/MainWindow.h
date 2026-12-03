#pragma once

#include "Settings.h"
#include "AudioCapture.h"
#include "SpeechEngine.h"
#include "ModelManager.h"
#include "TextInjector.h"
#include "FloatingHud.h"

#include <windows.h>
#include <shellapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <string>
#include <vector>
#include <deque>
#include <mutex>

namespace wd {

struct HistoryEntry {
    std::wstring timestamp;
    std::wstring text;
    std::wstring metaInfo; // e.g. "118 ms • 21.4x realtime • en • GPU"
};

class MainWindow {
public:
    MainWindow();
    ~MainWindow();

    bool Initialize(HINSTANCE hInst, int nCmdShow);
    int RunMessageLoop();

private:
    enum class Tab : int {
        Dictation = 0,
        Models    = 1,
        Settings  = 2
    };

    struct HitControl {
        int id = 0;
        D2D1_RECT_F rect{};
        std::string payload;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    // Direct2D / DirectWrite lifecycle & rendering
    bool InitD2D();
    void DiscardDeviceResources();
    bool EnsureRenderTarget();
    void Render();
    void RenderHeader(float width, float& curY);
    void RenderDictationTab(float width, float height, float startY);
    void RenderModelsTab(float width, float height, float startY);
    void RenderSettingsTab(float width, float height, float startY);

    void DrawRoundedRect(const D2D1_RECT_F& r, float radius, const D2D1_COLOR_F& fill,
                         const D2D1_COLOR_F* stroke = nullptr, float strokeWidth = 1.0f);
    void DrawPillButton(int id, const D2D1_RECT_F& r, const std::wstring& label,
                        const D2D1_COLOR_F& bg, const D2D1_COLOR_F& hoverBg,
                        const D2D1_COLOR_F& textColor, bool bold = true,
                        const std::string& payload = "");
    void DrawToggleRow(int id, float x, float& y, float w, const std::wstring& title,
                       const std::wstring& subtitle, bool checked);

    // Core dictation & model workflows
    void LoadEngineAsync(const std::string& modelId, BackendPreference backendPref);
    void StartDictation(bool triggeredFromStudioButton);
    void StopDictation(bool commitAudio);
    void ToggleDictation(bool triggeredFromStudioButton);
    void PromptAndTranscribeWavFile();
    void ExportHistoryToFile();
    void OnControlClicked(int id, const std::string& payload);

    // External cursor window tracking & microphone health
    bool IsValidExternalTargetWindow(HWND hwnd) const;
    void UpdateTrackedExternalWindow(HWND candidate);
    HWND ResolveActiveTargetWindow() const;
    bool IsCurrentSelectedMicMuted() const;
    static void CALLBACK ForegroundWinEventProc(HWINEVENTHOOK hHook, DWORD event, HWND hwnd,
                                                LONG idObject, LONG idChild, DWORD dwEventThread, DWORD dwmsEventTime);

    // System Tray
    void InitTrayIcon();
    void UpdateTrayIconState();
    void RemoveTrayIcon();
    void ShowTrayContextMenu();

    float PixelsToDips(int px) const { return static_cast<float>(px) * 96.0f / static_cast<float>(m_dpi); }

    HINSTANCE m_hInst = nullptr;
    HWND m_hwnd = nullptr;
    UINT m_dpi = 96;
    UINT m_taskbarCreatedMsg = 0;

    // Direct2D & DirectWrite resources
    ID2D1Factory* m_d2dFactory = nullptr;
    IDWriteFactory* m_dwriteFactory = nullptr;
    ID2D1HwndRenderTarget* m_rt = nullptr;
    ID2D1SolidColorBrush* m_brush = nullptr;
    IDWriteTextFormat* m_fmtTitle = nullptr;
    IDWriteTextFormat* m_fmtH2 = nullptr;
    IDWriteTextFormat* m_fmtBody = nullptr;
    IDWriteTextFormat* m_fmtBodyBold = nullptr;
    IDWriteTextFormat* m_fmtSmall = nullptr;
    IDWriteTextFormat* m_fmtCenterBold = nullptr;

    // Subsystems
    AppSettings m_settings;
    AudioCapture m_audio;
    SpeechEngine m_engine;
    ModelManager m_models;
    TextInjector m_injector;
    FloatingHud m_hud;

    std::vector<AudioDeviceInfo> m_microphones;

    // Application state
    Tab m_activeTab = Tab::Dictation;
    bool m_isDictating = false;
    bool m_dictationStartedFromStudio = false;
    bool m_engineLoading = false;
    bool m_zeroSignalAlertShown = false;
    HWINEVENTHOOK m_fgWinEventHook = nullptr;
    HWND m_lastExternalHwnd = nullptr;
    std::wstring m_lastExternalTitle;
    MicPrivacyState m_micPrivacyState = MicPrivacyState::Allowed;
    UINT m_healthTickCounter = 0;
    std::wstring m_statusBanner = L"Loading Whisper neural speech engine…";
    std::wstring m_livePartialText;

    std::mutex m_resultMutex;
    std::deque<TranscriptionResult> m_pendingResults;
    std::wstring m_pendingPartial;
    std::wstring m_pendingEngineStatus;

    std::deque<HistoryEntry> m_history;
    float m_scrollOffset = 0.0f;

    // Immediate-mode hit controls
    std::vector<HitControl> m_controls;
    int m_hoveredControlId = 0;
    D2D1_POINT_2F m_mouseDip{-1.0f, -1.0f};

    // Tray icons
    NOTIFYICONDATAW m_nid = {};
    HICON m_iconIdle = nullptr;
    HICON m_iconRecording = nullptr;
    bool m_trayAdded = false;
};

} // namespace wd
