#include "FloatingHud.h"
#include "resource.h"
#include <gdiplus.h>
#include <windowsx.h>
#include <cmath>
#include <algorithm>

namespace wd {

namespace {

constexpr wchar_t kHudClassName[] = L"WinDictateFloatingHudClass";
constexpr UINT_PTR kAnimTimerId = 1001;

void AddPillPath(Gdiplus::GraphicsPath& path, float x, float y, float w, float h) {
    float r = h;
    if (r > w) r = w;
    path.AddArc(x, y, r, r, 90.0f, 180.0f);
    path.AddArc(x + w - r, y, r, r, 270.0f, 180.0f);
    path.CloseFigure();
}

} // namespace

FloatingHud::FloatingHud() {
    m_bars.fill(0.06f);
}

FloatingHud::~FloatingHud() {
    Destroy();
}

bool FloatingHud::Create(HINSTANCE hInst, HWND notifyHwnd) {
    m_notifyHwnd = notifyHwnd;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &FloatingHud::WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kHudClassName;
    RegisterClassExW(&wc);

    // DPI scale pill dimensions
    HDC screenDc = GetDC(nullptr);
    int dpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);
    const float scale = static_cast<float>(dpi) / 96.0f;

    m_width = static_cast<int>(440.0f * scale);
    m_height = static_cast<int>(72.0f * scale);

    m_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kHudClassName,
        L"WinDictate HUD",
        WS_POPUP,
        0, 0, m_width, m_height,
        nullptr, nullptr, hInst, this);

    return m_hwnd != nullptr;
}

void FloatingHud::Destroy() {
    if (m_hwnd) {
        KillTimer(m_hwnd, kAnimTimerId);
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    m_visible = false;
}

void FloatingHud::PositionOnActiveMonitor(int savedX, int savedY) {
    // Find monitor containing the active foreground window (where user is typing)
    HWND fg = GetForegroundWindow();
    HMONITOR hMon = fg ? MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST)
                       : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);

    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMon, &mi)) {
        mi.rcWork = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    // Recompute DPI scaling for target monitor
    HDC screenDc = GetDC(nullptr);
    int dpi = screenDc ? GetDeviceCaps(screenDc, LOGPIXELSX) : 96;
    if (screenDc) ReleaseDC(nullptr, screenDc);
    const float scale = static_cast<float>(dpi) / 96.0f;
    m_width = static_cast<int>(440.0f * scale);
    m_height = static_cast<int>(72.0f * scale);

    if (savedX >= mi.rcWork.left - 40 && savedX <= mi.rcWork.right - 80 &&
        savedY >= mi.rcWork.top - 20 && savedY <= mi.rcWork.bottom - 30) {
        m_posX = savedX;
        m_posY = savedY;
    } else {
        const int workW = mi.rcWork.right - mi.rcWork.left;
        m_posX = mi.rcWork.left + (workW - m_width) / 2;
        m_posY = mi.rcWork.bottom - m_height - static_cast<int>(42.0f * scale);
    }

    if (m_hwnd) {
        SetWindowPos(m_hwnd, HWND_TOPMOST, m_posX, m_posY, m_width, m_height,
                     SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    }
}

void FloatingHud::ShowHud(int savedPosX, int savedPosY) {
    if (!m_hwnd) return;
    m_flashHideTick = 0;
    PositionOnActiveMonitor(savedPosX, savedPosY);
    m_visible = true;
    RenderLayeredPill();
    ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
    SetTimer(m_hwnd, kAnimTimerId, 16, nullptr); // 60 FPS smooth animation
}

void FloatingHud::HideHud() {
    if (!m_hwnd) return;
    KillTimer(m_hwnd, kAnimTimerId);
    ShowWindow(m_hwnd, SW_HIDE);
    m_visible = false;
    m_state = HudVisualState::Hidden;
}

void FloatingHud::SetState(HudVisualState state, const std::wstring& statusOrPreviewText) {
    m_state = state;
    if (!statusOrPreviewText.empty()) {
        m_text = statusOrPreviewText;
    }
    if (state == HudVisualState::SuccessFlash) {
        m_flashHideTick = GetTickCount64() + 950;
    } else {
        m_flashHideTick = 0;
    }
    if (m_visible) {
        RenderLayeredPill();
    }
}

void FloatingHud::UpdateWaveform(const std::array<float, 16>& bars, bool vadSpeechActive) {
    m_bars = bars;
    m_vadActive = vadSpeechActive;
    if (m_state == HudVisualState::Listening && vadSpeechActive) {
        m_state = HudVisualState::SpeechDetected;
    } else if (m_state == HudVisualState::SpeechDetected && !vadSpeechActive) {
        m_state = HudVisualState::Listening;
    }
}

void FloatingHud::RenderLayeredPill() {
    if (!m_hwnd || m_width <= 0 || m_height <= 0) return;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return;
    HDC memDc = CreateCompatibleDC(screenDc);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = m_width;
    bmi.bmiHeader.biHeight = -m_height; // Top-down 32-bit ARGB DIB
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pvBits = nullptr;
    HBITMAP hDib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &pvBits, nullptr, 0);
    if (!hDib) {
        DeleteDC(memDc);
        ReleaseDC(nullptr, screenDc);
        return;
    }

    HGDIOBJ oldBmp = SelectObject(memDc, hDib);

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.Clear(Gdiplus::Color(0, 0, 0, 0));

        const float w = static_cast<float>(m_width);
        const float h = static_cast<float>(m_height);
        const float scale = h / 72.0f;
        const float margin = 8.0f * scale;
        const float pillX = margin;
        const float pillY = margin;
        const float pillW = w - margin * 2.0f;
        const float pillH = h - margin * 2.0f;

        // Soft multi-layer ambient drop shadow
        for (int s = 3; s >= 1; --s) {
            const float expand = static_cast<float>(s) * 2.2f * scale;
            Gdiplus::GraphicsPath shadowPath;
            AddPillPath(shadowPath, pillX - expand * 0.5f, pillY - expand * 0.3f + 2.0f * scale,
                        pillW + expand, pillH + expand);
            Gdiplus::SolidBrush shadowBrush(Gdiplus::Color(static_cast<BYTE>(24 * (4 - s)), 0, 0, 0));
            g.FillPath(&shadowBrush, &shadowPath);
        }

        // Translucent obsidian dark-glass pill body
        Gdiplus::GraphicsPath bodyPath;
        AddPillPath(bodyPath, pillX, pillY, pillW, pillH);
        Gdiplus::LinearGradientBrush bodyBrush(
            Gdiplus::PointF(pillX, pillY),
            Gdiplus::PointF(pillX, pillY + pillH),
            Gdiplus::Color(242, 20, 23, 34),
            Gdiplus::Color(246, 13, 15, 23));
        g.FillPath(&bodyBrush, &bodyPath);

        // State-reactive glowing rim border
        Gdiplus::Color rimA(185, 99, 102, 241); // Indigo
        Gdiplus::Color rimB(185, 14, 165, 233); // Sky
        if (m_state == HudVisualState::SpeechDetected || m_vadActive) {
            rimA = Gdiplus::Color(235, 244, 63, 94);  // Vibrant Coral-Rose
            rimB = Gdiplus::Color(235, 56, 189, 248); // Electric Cyan
        } else if (m_state == HudVisualState::Transcribing) {
            rimA = Gdiplus::Color(225, 168, 85, 247); // Violet
            rimB = Gdiplus::Color(225, 45, 212, 191); // Teal
        } else if (m_state == HudVisualState::SuccessFlash) {
            rimA = Gdiplus::Color(230, 16, 185, 129); // Emerald
            rimB = Gdiplus::Color(230, 52, 211, 153);
        }

        Gdiplus::LinearGradientBrush rimBrush(
            Gdiplus::PointF(pillX, pillY),
            Gdiplus::PointF(pillX + pillW, pillY + pillH),
            rimA, rimB);
        Gdiplus::Pen rimPen(&rimBrush, 1.6f * scale);
        g.DrawPath(&rimPen, &bodyPath);

        // Left glowing status orb with microphone / check icon
        const float orbR = pillH * 0.66f;
        const float orbX = pillX + (pillH - orbR) * 0.5f;
        const float orbY = pillY + (pillH - orbR) * 0.5f;

        // Subtle pulse halo when speaking
        if (m_vadActive || m_state == HudVisualState::SpeechDetected) {
            const float pulse = 2.5f * scale * (0.5f + 0.5f * std::sin(m_animPhase * 4.5f));
            Gdiplus::SolidBrush haloBrush(Gdiplus::Color(60, 244, 63, 94));
            g.FillEllipse(&haloBrush, orbX - pulse, orbY - pulse, orbR + pulse * 2.0f, orbR + pulse * 2.0f);
        }

        Gdiplus::LinearGradientBrush orbBrush(
            Gdiplus::PointF(orbX, orbY),
            Gdiplus::PointF(orbX + orbR, orbY + orbR),
            rimA, rimB);
        g.FillEllipse(&orbBrush, orbX, orbY, orbR, orbR);

        // White microphone vector glyph inside orb
        Gdiplus::SolidBrush whiteBrush(Gdiplus::Color(255, 255, 255, 255));
        Gdiplus::Pen whitePen(Gdiplus::Color(255, 255, 255, 255), 1.9f * scale);
        whitePen.SetStartCap(Gdiplus::LineCapRound);
        whitePen.SetEndCap(Gdiplus::LineCapRound);

        if (m_state == HudVisualState::SuccessFlash) {
            // Crisp checkmark
            const float cx = orbX + orbR * 0.5f;
            const float cy = orbY + orbR * 0.5f;
            g.DrawLine(&whitePen, cx - 6.0f * scale, cy + 0.5f * scale, cx - 1.5f * scale, cy + 5.0f * scale);
            g.DrawLine(&whitePen, cx - 1.5f * scale, cy + 5.0f * scale, cx + 6.5f * scale, cy - 4.5f * scale);
        } else {
            const float mw = orbR * 0.24f;
            const float mx = orbX + (orbR - mw) * 0.5f;
            const float my = orbY + orbR * 0.22f;
            const float mh = orbR * 0.34f;
            Gdiplus::GraphicsPath micPath;
            micPath.AddArc(mx, my, mw, mw, 180.0f, 180.0f);
            micPath.AddArc(mx, my + mh - mw, mw, mw, 0.0f, 180.0f);
            micPath.CloseFigure();
            g.FillPath(&whiteBrush, &micPath);

            const float aw = orbR * 0.44f;
            const float ah = orbR * 0.36f;
            g.DrawArc(&whitePen, orbX + (orbR - aw) * 0.5f, orbY + orbR * 0.33f, aw, ah, 0.0f, 180.0f);
            g.DrawLine(&whitePen, orbX + orbR * 0.5f, orbY + orbR * 0.69f, orbX + orbR * 0.5f, orbY + orbR * 0.80f);
        }

        // 16-bar smooth macOS-style live audio waveform
        const float waveStartX = orbX + orbR + 11.0f * scale;
        const float barWidth = 3.0f * scale;
        const float barGap = 2.3f * scale;
        const float maxBarH = pillH * 0.56f;
        const float centerY = pillY + pillH * 0.5f;

        for (int i = 0; i < 16; ++i) {
            float norm = m_bars[i];
            if (m_state == HudVisualState::Transcribing) {
                norm = 0.22f + 0.55f * (0.5f + 0.5f * std::sin(m_animPhase * 6.5f - static_cast<float>(i) * 0.42f));
            } else if (!m_vadActive && m_state == HudVisualState::Listening) {
                // Subtle breathing idle wave
                norm = (std::max)(norm, 0.09f + 0.06f * (0.5f + 0.5f * std::sin(m_animPhase * 2.4f + static_cast<float>(i) * 0.4f)));
            }
            const float bh = std::clamp(norm * maxBarH, 4.0f * scale, maxBarH);
            const float bx = waveStartX + static_cast<float>(i) * (barWidth + barGap);
            const float by = centerY - bh * 0.5f;

            Gdiplus::GraphicsPath barPath;
            AddPillPath(barPath, bx, by, barWidth, bh);

            BYTE alpha = static_cast<BYTE>(std::clamp(145.0f + norm * 110.0f, 145.0f, 255.0f));
            Gdiplus::Color barColor = (m_vadActive || m_state == HudVisualState::SpeechDetected)
                ? Gdiplus::Color(alpha, 56, 189, 248)
                : Gdiplus::Color(alpha, 165, 180, 252);
            if (m_state == HudVisualState::SuccessFlash) {
                barColor = Gdiplus::Color(alpha, 52, 211, 153);
            }
            Gdiplus::SolidBrush barBrush(barColor);
            g.FillPath(&barBrush, &barPath);
        }

        const float waveEndX = waveStartX + 16.0f * (barWidth + barGap) + 8.0f * scale;

        // Right-side tactile Stop (commit) and Cancel buttons
        const float btnSize = 26.0f * scale;
        const float cancelX = pillX + pillW - 12.0f * scale - btnSize;
        const float stopX = cancelX - 6.0f * scale - btnSize;
        const float btnY = pillY + (pillH - btnSize) * 0.5f;

        m_stopBtnRect = {
            static_cast<LONG>(stopX), static_cast<LONG>(btnY),
            static_cast<LONG>(stopX + btnSize), static_cast<LONG>(btnY + btnSize)
        };
        m_cancelBtnRect = {
            static_cast<LONG>(cancelX), static_cast<LONG>(btnY),
            static_cast<LONG>(cancelX + btnSize), static_cast<LONG>(btnY + btnSize)
        };

        if (m_state != HudVisualState::SuccessFlash) {
            // Stop / Finish button
            Gdiplus::SolidBrush stopBg(m_hoverStop ? Gdiplus::Color(220, 239, 68, 68) : Gdiplus::Color(65, 255, 255, 255));
            g.FillEllipse(&stopBg, stopX, btnY, btnSize, btnSize);
            const float sq = 8.5f * scale;
            Gdiplus::SolidBrush stopFg(m_hoverStop ? Gdiplus::Color(255, 255, 255, 255) : Gdiplus::Color(235, 248, 113, 113));
            g.FillRectangle(&stopFg, stopX + (btnSize - sq) * 0.5f, btnY + (btnSize - sq) * 0.5f, sq, sq);

            // Cancel (X) button
            Gdiplus::SolidBrush cancelBg(m_hoverCancel ? Gdiplus::Color(110, 255, 255, 255) : Gdiplus::Color(40, 255, 255, 255));
            g.FillEllipse(&cancelBg, cancelX, btnY, btnSize, btnSize);
            Gdiplus::Pen xPen(Gdiplus::Color(215, 203, 213, 225), 1.7f * scale);
            xPen.SetStartCap(Gdiplus::LineCapRound);
            xPen.SetEndCap(Gdiplus::LineCapRound);
            const float xPad = 8.5f * scale;
            g.DrawLine(&xPen, cancelX + xPad, btnY + xPad, cancelX + btnSize - xPad, btnY + btnSize - xPad);
            g.DrawLine(&xPen, cancelX + btnSize - xPad, btnY + xPad, cancelX + xPad, btnY + btnSize - xPad);
        }

        // Live status or streaming partial transcript text
        const float textX = waveEndX;
        const float textRight = (m_state == HudVisualState::SuccessFlash)
            ? (pillX + pillW - 14.0f * scale)
            : (stopX - 8.0f * scale);
        const float textW = (std::max)(20.0f, textRight - textX);

        std::wstring displayStr = m_text;
        if (displayStr.size() > 34) {
            displayStr = L"…" + displayStr.substr(displayStr.size() - 33);
        }

        Gdiplus::FontFamily fontFamily(L"Segoe UI");
        Gdiplus::Font font(&fontFamily, 12.5f * scale, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::StringFormat fmt;
        fmt.SetAlignment(Gdiplus::StringAlignmentNear);
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        Gdiplus::SolidBrush textBrush(Gdiplus::Color(240, 241, 245, 249));
        Gdiplus::RectF textRect(textX, pillY, textW, pillH);
        g.DrawString(displayStr.c_str(), -1, &font, textRect, &fmt, &textBrush);
    }

    POINT ptSrc = {0, 0};
    POINT ptDst = {m_posX, m_posY};
    SIZE wndSize = {m_width, m_height};
    BLENDFUNCTION blend = {};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;

    UpdateLayeredWindow(m_hwnd, screenDc, &ptDst, &wndSize, memDc, &ptSrc, 0, &blend, ULW_ALPHA);

    SelectObject(memDc, oldBmp);
    DeleteObject(hDib);
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
}

LRESULT CALLBACK FloatingHud::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FloatingHud* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<FloatingHud*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->m_hwnd = hwnd;
    } else {
        self = reinterpret_cast<FloatingHud*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT FloatingHud::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        // CRITICAL: Never steal focus from the user's active editor!
        return MA_NOACTIVATE;

    case WM_TIMER:
        if (wParam == kAnimTimerId && m_visible) {
            m_animPhase += 0.032f;
            if (m_flashHideTick != 0 && GetTickCount64() >= m_flashHideTick) {
                m_flashHideTick = 0;
                HideHud();
                return 0;
            }
            RenderLayeredPill();
        }
        return 0;

    case WM_MOUSEMOVE: {
        POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (m_dragging) {
            POINT curScreen = {};
            GetCursorPos(&curScreen);
            m_posX = m_dragStartWinX + (curScreen.x - m_dragStartScreen.x);
            m_posY = m_dragStartWinY + (curScreen.y - m_dragStartScreen.y);
            SetWindowPos(m_hwnd, HWND_TOPMOST, m_posX, m_posY, 0, 0,
                         SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
            return 0;
        }
        bool hStop = (PtInRect(&m_stopBtnRect, pt) != 0);
        bool hCancel = (PtInRect(&m_cancelBtnRect, pt) != 0);
        if (hStop != m_hoverStop || hCancel != m_hoverCancel) {
            m_hoverStop = hStop;
            m_hoverCancel = hCancel;
            RenderLayeredPill();
        }
        TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, m_hwnd, 0};
        TrackMouseEvent(&tme);
        return 0;
    }

    case WM_MOUSELEAVE:
        m_hoverStop = false;
        m_hoverCancel = false;
        if (m_visible) RenderLayeredPill();
        return 0;

    case WM_LBUTTONDOWN: {
        POINT pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        if (m_state != HudVisualState::SuccessFlash) {
            if (PtInRect(&m_stopBtnRect, pt)) {
                if (m_notifyHwnd) {
                    PostMessageW(m_notifyHwnd, WM_APP_HUD_ACTION, static_cast<WPARAM>(HudUserAction::StopAndCommit), 0);
                }
                return 0;
            }
            if (PtInRect(&m_cancelBtnRect, pt)) {
                if (m_notifyHwnd) {
                    PostMessageW(m_notifyHwnd, WM_APP_HUD_ACTION, static_cast<WPARAM>(HudUserAction::Cancel), 0);
                }
                return 0;
            }
        }
        m_dragging = true;
        GetCursorPos(&m_dragStartScreen);
        m_dragStartWinX = m_posX;
        m_dragStartWinY = m_posY;
        SetCapture(m_hwnd);
        return 0;
    }

    case WM_LBUTTONUP:
        if (m_dragging) {
            m_dragging = false;
            ReleaseCapture();
            if (m_notifyHwnd) {
                PostMessageW(m_notifyHwnd, WM_APP_HUD_ACTION, static_cast<WPARAM>(HudUserAction::PositionMoved), 0);
            }
        }
        return 0;
    }
    return DefWindowProcW(m_hwnd, msg, wParam, lParam);
}

} // namespace wd
