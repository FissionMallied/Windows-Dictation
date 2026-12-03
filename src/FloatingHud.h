#pragma once

#include <windows.h>
#include <string>
#include <array>

namespace wd {

enum class HudVisualState {
    Hidden = 0,
    Listening,
    SpeechDetected,
    Transcribing,
    SuccessFlash
};

enum class HudUserAction : WPARAM {
    StopAndCommit = 1,
    Cancel        = 2,
    PositionMoved = 3
};

class FloatingHud {
public:
    FloatingHud();
    ~FloatingHud();

    bool Create(HINSTANCE hInst, HWND notifyHwnd);
    void Destroy();

    void ShowHud(int savedPosX, int savedPosY);
    void HideHud();
    bool IsVisible() const { return m_visible; }
    HWND GetHwnd() const { return m_hwnd; }

    void SetState(HudVisualState state, const std::wstring& statusOrPreviewText);
    void UpdateWaveform(const std::array<float, 16>& bars, bool vadSpeechActive);

    void GetPosition(int& outX, int& outY) const { outX = m_posX; outY = m_posY; }

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    void PositionOnActiveMonitor(int savedX, int savedY);
    void RenderLayeredPill();

    HWND m_hwnd = nullptr;
    HWND m_notifyHwnd = nullptr;
    bool m_visible = false;

    HudVisualState m_state = HudVisualState::Hidden;
    std::wstring m_text = L"Listening…";
    std::array<float, 16> m_bars{};
    bool m_vadActive = false;
    float m_animPhase = 0.0f;
    ULONGLONG m_flashHideTick = 0;

    int m_width = 430;
    int m_height = 68;
    int m_posX = -1;
    int m_posY = -1;

    // Non-activating mouse interaction (stop / cancel buttons & pill drag)
    RECT m_stopBtnRect{};
    RECT m_cancelBtnRect{};
    bool m_hoverStop = false;
    bool m_hoverCancel = false;
    bool m_dragging = false;
    POINT m_dragStartScreen{};
    int m_dragStartWinX = 0;
    int m_dragStartWinY = 0;
};

} // namespace wd
