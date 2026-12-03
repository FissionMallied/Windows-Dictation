#include "SetupArchive.h"
#include "InstallerResource.h"

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <dwmapi.h>
#include <d2d1.h>
#include <dwrite.h>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <thread>
#include <mutex>
#include <vector>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif
#ifndef DWMWA_WINDOW_CORNER_PREFERENCE
#define DWMWA_WINDOW_CORNER_PREFERENCE 33
#endif

namespace fs = std::filesystem;

namespace {

void EnsureCliStdout() {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hOut && hOut != INVALID_HANDLE_VALUE) {
        DWORD ft = GetFileType(hOut);
        if (ft == FILE_TYPE_PIPE || ft == FILE_TYPE_DISK || ft == FILE_TYPE_CHAR) {
            return; // Already redirected or inherited valid handle — do NOT clobber with AttachConsole!
        }
    }
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        HANDLE hCon = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hCon != INVALID_HANDLE_VALUE) {
            SetStdHandle(STD_OUTPUT_HANDLE, hCon);
        }
    }
}

void WriteStdoutUtf8(const std::wstring& w) {
    EnsureCliStdout();
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) return;
    int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return;
    std::string utf8(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), utf8.data(), len, nullptr, nullptr);
    DWORD written = 0;
    WriteFile(hOut, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
    FlushFileBuffers(hOut);
}

D2D1_COLOR_F ColorRgba(uint8_t r, uint8_t g, uint8_t b, float a = 1.0f) {
    return D2D1::ColorF(r / 255.0f, g / 255.0f, b / 255.0f, a);
}

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

class SetupWizardWindow {
public:
    SetupWizardWindow(std::wstring selfExe, wdsetup::ArchiveMetadata meta)
        : m_selfExe(std::move(selfExe)), m_meta(std::move(meta)) {
        m_opts.targetDir = wdsetup::SetupEngine::GetDefaultInstallDir();
        const bool hasNvidia = wdsetup::SetupEngine::DetectNvidiaGpu(m_gpuBadge);
        m_opts.includeCudaRuntime = hasNvidia && (m_meta.cudaBytes > 0);
        m_opts.createShortcuts = true;
        m_opts.runAtStartup = true;
        m_opts.launchAfterInstall = true;
    }

    ~SetupWizardWindow() {
        SafeRelease(m_brush);
        SafeRelease(m_rt);
        SafeRelease(m_fmtTitle);
        SafeRelease(m_fmtH2);
        SafeRelease(m_fmtBody);
        SafeRelease(m_fmtBold);
        SafeRelease(m_fmtSmall);
        SafeRelease(m_fmtBtn);
        SafeRelease(m_dwrite);
        SafeRelease(m_d2d);
    }

    bool Create(HINSTANCE hInst) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &m_d2d))) return false;
        if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                       reinterpret_cast<IUnknown**>(&m_dwrite)))) return false;

        auto makeFmt = [&](float pt, DWRITE_FONT_WEIGHT w, IDWriteTextFormat** out, bool center = false) {
            m_dwrite->CreateTextFormat(L"Segoe UI Variable Display", nullptr, w,
                                       DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, pt, L"en-us", out);
            if (!*out) {
                m_dwrite->CreateTextFormat(L"Segoe UI", nullptr, w,
                                           DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, pt, L"en-us", out);
            }
            if (*out && center) {
                (*out)->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                (*out)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        };

        makeFmt(22.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtTitle);
        makeFmt(15.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtH2);
        makeFmt(13.0f, DWRITE_FONT_WEIGHT_NORMAL, &m_fmtBody);
        makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtBold);
        makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, &m_fmtSmall);
        makeFmt(13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, &m_fmtBtn, true);

        WNDCLASSEXW wc = {};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = &SetupWizardWindow::WndProc;
        wc.hInstance = hInst;
        wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(IDI_SETUP_ICON));
        wc.hIconSm = wc.hIcon;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"WinDictateSetupWizardClass";
        RegisterClassExW(&wc);

        HDC sdc = GetDC(nullptr);
        int dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSX) : 96;
        if (sdc) ReleaseDC(nullptr, sdc);
        m_dpi = (dpi > 0) ? static_cast<UINT>(dpi) : 96;
        const float scale = static_cast<float>(m_dpi) / 96.0f;

        RECT clientRc = {0, 0, static_cast<LONG>(680.0f * scale), static_cast<LONG>(530.0f * scale)};
        const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
        AdjustWindowRect(&clientRc, style, FALSE);
        const int winW = clientRc.right - clientRc.left;
        const int winH = clientRc.bottom - clientRc.top;

        RECT work = {};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const int winX = work.left + ((work.right - work.left) - winW) / 2;
        const int winY = work.top + ((work.bottom - work.top) - winH) / 2;

        m_hwnd = CreateWindowExW(
            WS_EX_APPWINDOW,
            wc.lpszClassName,
            L"WinDictate Setup — Offline Neural Dictation",
            style,
            winX, winY, winW, winH,
            nullptr, nullptr, hInst, this);
        if (!m_hwnd) return false;

        BOOL dark = TRUE;
        DwmSetWindowAttribute(m_hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
        DWORD roundPref = 2;
        DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &roundPref, sizeof(roundPref));

        ShowWindow(m_hwnd, SW_SHOW);
        UpdateWindow(m_hwnd);
        return true;
    }

    int RunLoop() {
        MSG msg = {};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return static_cast<int>(msg.wParam);
    }

private:
    enum class Stage { Configure, Installing, Complete, Failed };
    enum HitId : int {
        HIT_NONE = 0,
        HIT_BROWSE = 1,
        HIT_CHK_CUDA = 2,
        HIT_CHK_SHORTCUTS = 3,
        HIT_CHK_STARTUP = 4,
        HIT_CHK_LAUNCH = 5,
        HIT_INSTALL = 6,
        HIT_CANCEL = 7,
        HIT_FINISH = 8
    };
    struct HitBox { int id; D2D1_RECT_F rc; };

    float ToDip(int px) const { return static_cast<float>(px) * 96.0f / static_cast<float>(m_dpi); }

    bool EnsureTarget() {
        if (m_rt) return true;
        RECT rc = {};
        GetClientRect(m_hwnd, &rc);
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
        props.dpiX = static_cast<float>(m_dpi);
        props.dpiY = static_cast<float>(m_dpi);
        if (FAILED(m_d2d->CreateHwndRenderTarget(
                props, D2D1::HwndRenderTargetProperties(m_hwnd, D2D1::SizeU(rc.right - rc.left, rc.bottom - rc.top)), &m_rt))) {
            return false;
        }
        m_rt->CreateSolidColorBrush(ColorRgba(255, 255, 255), &m_brush);
        return m_brush != nullptr;
    }

    void FillRound(const D2D1_RECT_F& r, float rad, const D2D1_COLOR_F& fill, const D2D1_COLOR_F* border = nullptr) {
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, rad, rad);
        m_brush->SetColor(fill);
        m_rt->FillRoundedRectangle(rr, m_brush);
        if (border) {
            m_brush->SetColor(*border);
            m_rt->DrawRoundedRectangle(rr, m_brush, 1.0f);
        }
    }

    void DrawBtn(int id, const D2D1_RECT_F& r, const std::wstring& txt,
                 const D2D1_COLOR_F& bg, const D2D1_COLOR_F& hoverBg, const D2D1_COLOR_F& fg) {
        const bool hov = (m_hoverId == id);
        D2D1_COLOR_F b = ColorRgba(255, 255, 255, hov ? 0.22f : 0.08f);
        FillRound(r, 9.0f, hov ? hoverBg : bg, &b);
        m_brush->SetColor(fg);
        m_rt->DrawTextW(txt.c_str(), static_cast<UINT32>(txt.size()), m_fmtBtn, r, m_brush);
        m_hits.push_back({id, r});
    }

    void DrawCheckboxRow(int id, float x, float& y, float w, const std::wstring& title, const std::wstring& sub, bool checked, bool enabled = true) {
        D2D1_RECT_F card = D2D1::RectF(x, y, x + w, y + 50.0f);
        const bool hov = enabled && (m_hoverId == id);
        D2D1_COLOR_F border = ColorRgba(255, 255, 255, hov ? 0.16f : 0.06f);
        FillRound(card, 9.0f, hov ? ColorRgba(29, 35, 53) : ColorRgba(21, 26, 39), &border);

        // Checkbox indicator
        D2D1_RECT_F box = D2D1::RectF(x + 14.0f, y + 15.0f, x + 34.0f, y + 35.0f);
        D2D1_COLOR_F boxBorder = checked ? ColorRgba(99, 102, 241) : ColorRgba(100, 116, 139);
        FillRound(box, 5.0f, checked ? ColorRgba(79, 70, 229) : ColorRgba(15, 23, 42), &boxBorder);
        if (checked) {
            m_brush->SetColor(ColorRgba(255, 255, 255));
            m_rt->DrawLine(D2D1::Point2F(x + 18.5f, y + 25.0f), D2D1::Point2F(x + 22.5f, y + 29.5f), m_brush, 2.2f);
            m_rt->DrawLine(D2D1::Point2F(x + 22.5f, y + 29.5f), D2D1::Point2F(x + 30.0f, y + 20.0f), m_brush, 2.2f);
        }

        m_brush->SetColor(enabled ? ColorRgba(241, 245, 249) : ColorRgba(100, 116, 139));
        m_rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), m_fmtBold,
                        D2D1::RectF(x + 46.0f, y + 7.0f, x + w - 14.0f, y + 26.0f), m_brush);

        m_brush->SetColor(ColorRgba(148, 163, 184));
        m_rt->DrawTextW(sub.c_str(), static_cast<UINT32>(sub.size()), m_fmtSmall,
                        D2D1::RectF(x + 46.0f, y + 27.0f, x + w - 14.0f, y + 46.0f), m_brush);

        if (enabled) m_hits.push_back({id, card});
        y += 57.0f;
    }

    void Render() {
        if (!EnsureTarget()) return;
        m_hits.clear();
        m_rt->BeginDraw();
        m_rt->Clear(ColorRgba(13, 16, 25));

        const D2D1_SIZE_F sz = m_rt->GetSize();
        const float pad = 28.0f;
        const float w = sz.width - pad * 2.0f;

        // Top Banner
        m_brush->SetColor(ColorRgba(19, 24, 38));
        m_rt->FillRectangle(D2D1::RectF(0.0f, 0.0f, sz.width, 96.0f), m_brush);
        m_brush->SetColor(ColorRgba(99, 102, 241, 0.35f));
        m_rt->DrawLine(D2D1::Point2F(0.0f, 96.0f), D2D1::Point2F(sz.width, 96.0f), m_brush, 1.0f);

        const std::wstring hdr = L"WinDictate v1.0 Setup";
        m_brush->SetColor(ColorRgba(248, 250, 252));
        m_rt->DrawTextW(hdr.c_str(), static_cast<UINT32>(hdr.size()), m_fmtTitle,
                        D2D1::RectF(pad, 18.0f, sz.width - pad, 48.0f), m_brush);

        const std::wstring subHdr = L"100% Offline macOS-Grade Neural Speech-to-Text • " + m_gpuBadge;
        m_brush->SetColor(ColorRgba(125, 211, 252));
        m_rt->DrawTextW(subHdr.c_str(), static_cast<UINT32>(subHdr.size()), m_fmtSmall,
                        D2D1::RectF(pad, 54.0f, sz.width - pad, 80.0f), m_brush);

        if (m_stage == Stage::Configure) {
            float y = 114.0f;
            const std::wstring dirLbl = L"INSTALLATION DIRECTORY";
            m_brush->SetColor(ColorRgba(148, 163, 184));
            m_rt->DrawTextW(dirLbl.c_str(), static_cast<UINT32>(dirLbl.size()), m_fmtSmall,
                            D2D1::RectF(pad, y, pad + w, y + 18.0f), m_brush);
            y += 22.0f;

            D2D1_RECT_F dirBox = D2D1::RectF(pad, y, pad + w - 108.0f, y + 40.0f);
            D2D1_COLOR_F dirBorder = ColorRgba(255, 255, 255, 0.10f);
            FillRound(dirBox, 8.0f, ColorRgba(20, 25, 38), &dirBorder);
            m_brush->SetColor(ColorRgba(241, 245, 249));
            m_rt->DrawTextW(m_opts.targetDir.c_str(), static_cast<UINT32>(m_opts.targetDir.size()), m_fmtBody,
                            D2D1::RectF(dirBox.left + 12.0f, dirBox.top + 9.0f, dirBox.right - 10.0f, dirBox.bottom), m_brush);

            DrawBtn(HIT_BROWSE, D2D1::RectF(pad + w - 98.0f, y, pad + w, y + 40.0f), L"Browse…",
                    ColorRgba(35, 43, 64), ColorRgba(55, 68, 99), ColorRgba(226, 232, 240));
            y += 54.0f;

            std::wostringstream cudaSub;
            cudaSub << L"Includes CUDA 11.8 + cuBLAS + ggml-cuda ("
                    << std::fixed << std::setprecision(0) << (m_meta.cudaBytes / (1024.0 * 1024.0))
                    << L" MB) for ~120ms RTX/GTX GPU dictation";
            DrawCheckboxRow(HIT_CHK_CUDA, pad, y, w,
                            L"NVIDIA CUDA GPU Acceleration Runtime",
                            cudaSub.str(), m_opts.includeCudaRuntime, m_meta.cudaBytes > 0);

            DrawCheckboxRow(HIT_CHK_SHORTCUTS, pad, y, w,
                            L"Create Desktop & Start Menu Shortcuts",
                            L"Adds WinDictate shortcuts for quick access",
                            m_opts.createShortcuts);

            DrawCheckboxRow(HIT_CHK_STARTUP, pad, y, w,
                            L"Start WinDictate in System Tray on Windows Login",
                            L"Keeps Double-Tap Right Ctrl & Ctrl+Shift+Space always ready like macOS",
                            m_opts.runAtStartup);

            DrawCheckboxRow(HIT_CHK_LAUNCH, pad, y, w,
                            L"Launch WinDictate Studio after installation",
                            L"Immediately start dictating as soon as setup finishes",
                            m_opts.launchAfterInstall);

            // Footer summary + buttons
            const double reqMb = static_cast<double>(m_meta.coreBytes + (m_opts.includeCudaRuntime ? m_meta.cudaBytes : 0)) / (1024.0 * 1024.0);
            std::wostringstream sizeTxt;
            sizeTxt << L"Required disk space: " << std::fixed << std::setprecision(0) << reqMb << L" MB (includes Whisper Large-v3-Turbo offline model)";
            m_brush->SetColor(ColorRgba(148, 163, 184));
            m_rt->DrawTextW(sizeTxt.str().c_str(), static_cast<UINT32>(sizeTxt.str().size()), m_fmtSmall,
                            D2D1::RectF(pad, sz.height - 50.0f, pad + 380.0f, sz.height - 20.0f), m_brush);

            DrawBtn(HIT_CANCEL, D2D1::RectF(sz.width - pad - 246.0f, sz.height - 58.0f, sz.width - pad - 150.0f, sz.height - 18.0f),
                    L"Cancel", ColorRgba(30, 41, 59), ColorRgba(51, 65, 85), ColorRgba(203, 213, 225));
            DrawBtn(HIT_INSTALL, D2D1::RectF(sz.width - pad - 140.0f, sz.height - 58.0f, sz.width - pad, sz.height - 18.0f),
                    L"Install Now", ColorRgba(79, 70, 229), ColorRgba(99, 102, 241), ColorRgba(255, 255, 255));
        } else if (m_stage == Stage::Installing) {
            int pct = 0;
            std::wstring status;
            {
                std::lock_guard<std::mutex> lk(m_progMutex);
                pct = m_progressPct;
                status = m_progressText;
            }

            const std::wstring instHdr = L"Installing WinDictate & Offline Neural Models…";
            m_brush->SetColor(ColorRgba(248, 250, 252));
            m_rt->DrawTextW(instHdr.c_str(), static_cast<UINT32>(instHdr.size()), m_fmtH2,
                            D2D1::RectF(pad, 195.0f, pad + w, 225.0f), m_brush);

            D2D1_RECT_F barBg = D2D1::RectF(pad, 240.0f, pad + w, 260.0f);
            FillRound(barBg, 10.0f, ColorRgba(30, 41, 59));

            const float fillW = (std::max)(18.0f, w * (static_cast<float>(pct) / 100.0f));
            FillRound(D2D1::RectF(pad, 240.0f, pad + fillW, 260.0f), 10.0f, ColorRgba(56, 189, 248));

            std::wstring pctLine = std::to_wstring(pct) + L"%  —  " + status;
            m_brush->SetColor(ColorRgba(186, 230, 253));
            m_rt->DrawTextW(pctLine.c_str(), static_cast<UINT32>(pctLine.size()), m_fmtBody,
                            D2D1::RectF(pad, 274.0f, pad + w, 310.0f), m_brush);
        } else if (m_stage == Stage::Complete) {
            D2D1_RECT_F card = D2D1::RectF(pad, 130.0f, pad + w, 390.0f);
            D2D1_COLOR_F border = ColorRgba(16, 185, 129, 0.45f);
            FillRound(card, 12.0f, ColorRgba(18, 32, 36), &border);

            const std::wstring doneTitle = L"✓  WinDictate Has Been Installed Successfully!";
            m_brush->SetColor(ColorRgba(110, 231, 183));
            m_rt->DrawTextW(doneTitle.c_str(), static_cast<UINT32>(doneTitle.size()), m_fmtH2,
                            D2D1::RectF(pad + 22.0f, 152.0f, pad + w - 22.0f, 184.0f), m_brush);

            std::wstring guide =
                L"Installed to:  " + m_opts.targetDir + L"\n\n"
                L"Quick Start Shortcuts (Works in every Windows app):\n"
                L"  •  Double-Tap Right Ctrl  —  Start / stop continuous hands-free dictation\n"
                L"  •  Ctrl + Shift + Space   —  Tap to toggle, or hold for Push-to-Talk\n"
                L"  •  Esc                    —  Cancel active dictation\n"
                L"  •  Voice commands         —  Say “new line”, “new paragraph”, or “scratch that”";
            m_brush->SetColor(ColorRgba(226, 232, 240));
            m_rt->DrawTextW(guide.c_str(), static_cast<UINT32>(guide.size()), m_fmtBody,
                            D2D1::RectF(pad + 22.0f, 196.0f, pad + w - 22.0f, 375.0f), m_brush);

            DrawBtn(HIT_FINISH, D2D1::RectF(sz.width - pad - 150.0f, sz.height - 58.0f, sz.width - pad, sz.height - 18.0f),
                    m_opts.launchAfterInstall ? L"Finish & Launch" : L"Finish",
                    ColorRgba(16, 185, 129), ColorRgba(52, 211, 153), ColorRgba(10, 20, 20));
        } else if (m_stage == Stage::Failed) {
            const std::wstring errHdr = L"Installation Failed";
            m_brush->SetColor(ColorRgba(248, 113, 113));
            m_rt->DrawTextW(errHdr.c_str(), static_cast<UINT32>(errHdr.size()), m_fmtH2,
                            D2D1::RectF(pad, 160.0f, pad + w, 190.0f), m_brush);

            m_brush->SetColor(ColorRgba(226, 232, 240));
            m_rt->DrawTextW(m_errorMsg.c_str(), static_cast<UINT32>(m_errorMsg.size()), m_fmtBody,
                            D2D1::RectF(pad, 204.0f, pad + w, 340.0f), m_brush);

            DrawBtn(HIT_CANCEL, D2D1::RectF(sz.width - pad - 130.0f, sz.height - 58.0f, sz.width - pad, sz.height - 18.0f),
                    L"Close", ColorRgba(30, 41, 59), ColorRgba(51, 65, 85), ColorRgba(241, 245, 249));
        }

        if (m_rt->EndDraw() == D2DERR_RECREATE_TARGET) {
            SafeRelease(m_brush);
            SafeRelease(m_rt);
        }
    }

    void BrowseForFolder() {
        IFileOpenDialog* pfd = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_IFileOpenDialog, reinterpret_cast<void**>(&pfd))) && pfd) {
            DWORD opts = 0;
            pfd->GetOptions(&opts);
            pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
            pfd->SetTitle(L"Choose WinDictate Installation Folder");
            if (SUCCEEDED(pfd->Show(m_hwnd))) {
                IShellItem* psi = nullptr;
                if (SUCCEEDED(pfd->GetResult(&psi)) && psi) {
                    PWSTR path = nullptr;
                    if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                        fs::path picked(path);
                        CoTaskMemFree(path);
                        if (_wcsicmp(picked.filename().c_str(), L"WinDictate") != 0) {
                            picked /= L"WinDictate";
                        }
                        m_opts.targetDir = picked.wstring();
                    }
                    psi->Release();
                }
            }
            pfd->Release();
            InvalidateRect(m_hwnd, nullptr, FALSE);
        }
    }

    void BeginInstallAsync() {
        m_stage = Stage::Installing;
        {
            std::lock_guard<std::mutex> lk(m_progMutex);
            m_progressPct = 1;
            m_progressText = L"Initializing setup…";
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);

        const std::wstring selfPath = m_selfExe;
        const wdsetup::ArchiveMetadata metaCopy = m_meta;
        const wdsetup::InstallOptions optsCopy = m_opts;
        HWND hwnd = m_hwnd;

        std::thread([this, selfPath, metaCopy, optsCopy, hwnd]() {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            std::wstring err;
            bool ok = wdsetup::SetupEngine::PerformInstallation(
                selfPath,
                metaCopy,
                optsCopy,
                [this, hwnd](int pct, const std::wstring& txt) {
                    {
                        std::lock_guard<std::mutex> lk(m_progMutex);
                        m_progressPct = pct;
                        m_progressText = txt;
                    }
                    PostMessageW(hwnd, WM_SETUP_PROGRESS, 0, 0);
                },
                err);

            if (SUCCEEDED(hr)) CoUninitialize();
            {
                std::lock_guard<std::mutex> lk(m_progMutex);
                m_errorMsg = err;
            }
            PostMessageW(hwnd, WM_SETUP_FINISHED, ok ? 1 : 0, 0);
        }).detach();
    }

    void OnClick(int id) {
        switch (id) {
        case HIT_BROWSE: BrowseForFolder(); break;
        case HIT_CHK_CUDA: m_opts.includeCudaRuntime = !m_opts.includeCudaRuntime; break;
        case HIT_CHK_SHORTCUTS: m_opts.createShortcuts = !m_opts.createShortcuts; break;
        case HIT_CHK_STARTUP: m_opts.runAtStartup = !m_opts.runAtStartup; break;
        case HIT_CHK_LAUNCH: m_opts.launchAfterInstall = !m_opts.launchAfterInstall; break;
        case HIT_INSTALL: BeginInstallAsync(); break;
        case HIT_CANCEL: DestroyWindow(m_hwnd); break;
        case HIT_FINISH:
            if (m_opts.launchAfterInstall) {
                fs::path exe = fs::path(m_opts.targetDir) / L"WinDictate.exe";
                ShellExecuteW(nullptr, L"open", exe.c_str(), nullptr, m_opts.targetDir.c_str(), SW_SHOWNORMAL);
            }
            DestroyWindow(m_hwnd);
            break;
        }
        InvalidateRect(m_hwnd, nullptr, FALSE);
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
        SetupWizardWindow* self = nullptr;
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<SetupWizardWindow*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->m_hwnd = hwnd;
        } else {
            self = reinterpret_cast<SetupWizardWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        return self ? self->HandleMsg(msg, wp, lp) : DefWindowProcW(hwnd, msg, wp, lp);
    }

    LRESULT HandleMsg(UINT msg, WPARAM wp, LPARAM lp) {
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
        case WM_MOUSEMOVE: {
            float x = ToDip(GET_X_LPARAM(lp));
            float y = ToDip(GET_Y_LPARAM(lp));
            int hov = 0;
            for (const auto& h : m_hits) {
                if (x >= h.rc.left && x <= h.rc.right && y >= h.rc.top && y <= h.rc.bottom) {
                    hov = h.id;
                    break;
                }
            }
            if (hov != m_hoverId) {
                m_hoverId = hov;
                SetCursor(LoadCursorW(nullptr, hov ? IDC_HAND : IDC_ARROW));
                InvalidateRect(m_hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            float x = ToDip(GET_X_LPARAM(lp));
            float y = ToDip(GET_Y_LPARAM(lp));
            for (const auto& h : m_hits) {
                if (x >= h.rc.left && x <= h.rc.right && y >= h.rc.top && y <= h.rc.bottom) {
                    OnClick(h.id);
                    break;
                }
            }
            return 0;
        }
        case WM_SETUP_PROGRESS:
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        case WM_SETUP_FINISHED:
            m_stage = (wp == 1) ? Stage::Complete : Stage::Failed;
            InvalidateRect(m_hwnd, nullptr, FALSE);
            return 0;
        case WM_CLOSE:
            if (m_stage == Stage::Installing) return 0; // Prevent mid-write corruption
            DestroyWindow(m_hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        }
        return DefWindowProcW(m_hwnd, msg, wp, lp);
    }

    std::wstring m_selfExe;
    wdsetup::ArchiveMetadata m_meta;
    wdsetup::InstallOptions m_opts;
    std::wstring m_gpuBadge;

    HWND m_hwnd = nullptr;
    UINT m_dpi = 96;
    Stage m_stage = Stage::Configure;

    ID2D1Factory* m_d2d = nullptr;
    IDWriteFactory* m_dwrite = nullptr;
    ID2D1HwndRenderTarget* m_rt = nullptr;
    ID2D1SolidColorBrush* m_brush = nullptr;
    IDWriteTextFormat* m_fmtTitle = nullptr;
    IDWriteTextFormat* m_fmtH2 = nullptr;
    IDWriteTextFormat* m_fmtBody = nullptr;
    IDWriteTextFormat* m_fmtBold = nullptr;
    IDWriteTextFormat* m_fmtSmall = nullptr;
    IDWriteTextFormat* m_fmtBtn = nullptr;

    std::vector<HitBox> m_hits;
    int m_hoverId = 0;

    std::mutex m_progMutex;
    int m_progressPct = 0;
    std::wstring m_progressText;
    std::wstring m_errorMsg;
};

} // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE /*hPrev*/, PWSTR /*cmdLine*/, int /*show*/) {
    wchar_t selfBuf[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, selfBuf, static_cast<DWORD>(std::size(selfBuf)));
    const std::wstring selfExe(selfBuf);

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool silentMode = false;
    std::wstring customDir;
    bool forceNoCuda = false;
    bool forceNoShortcuts = false;
    bool forceNoStartup = false;
    bool forceNoRegistry = false;

    if (argv) {
        // 1. Builder mode: WinDictateSetupStub.exe --pack <project_root> <output_setup_exe>
        for (int i = 1; i < argc; ++i) {
            std::wstring arg = argv[i];
            if (arg == L"--pack" && i + 2 < argc) {
                std::wstring rootDir = argv[i + 1];
                std::wstring outSetup = argv[i + 2];
                LocalFree(argv);

                std::wstring log;
                bool ok = wdsetup::SetupEngine::BuildSelfExtractingInstaller(selfExe, rootDir, outSetup, log);
                WriteStdoutUtf8(log);
                return ok ? 0 : 2;
            }
            if (arg == L"--silent" || arg == L"/S" || arg == L"/s") {
                silentMode = true;
            } else if (arg.rfind(L"--dir=", 0) == 0) {
                customDir = arg.substr(6);
            } else if (arg == L"--no-cuda") {
                forceNoCuda = true;
            } else if (arg == L"--no-shortcuts") {
                forceNoShortcuts = true;
            } else if (arg == L"--no-startup") {
                forceNoStartup = true;
            } else if (arg == L"--no-registry" || arg == L"--portable") {
                forceNoRegistry = true;
                forceNoShortcuts = true;
                forceNoStartup = true;
            }
        }
        LocalFree(argv);
    }

    HRESULT hrCom = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    wdsetup::ArchiveMetadata meta;
    std::wstring metaErr;
    if (!wdsetup::SetupEngine::ReadEmbeddedArchiveMetadata(selfExe, meta, &metaErr)) {
        if (silentMode) {
            WriteStdoutUtf8(L"ERROR: " + metaErr + L"\r\n");
        } else {
            MessageBoxW(nullptr,
                        (metaErr + L"\n\nRun WinDictateSetupStub.exe --pack <ProjectRoot> <WinDictate-Setup.exe> to build the installer.").c_str(),
                        L"WinDictate Setup", MB_ICONERROR);
        }
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return 3;
    }

    if (silentMode) {
        std::wstring gpuHint;
        const bool hasNvidia = wdsetup::SetupEngine::DetectNvidiaGpu(gpuHint);

        wdsetup::InstallOptions opts;
        opts.targetDir = customDir.empty() ? wdsetup::SetupEngine::GetDefaultInstallDir() : customDir;
        opts.includeCudaRuntime = !forceNoCuda && hasNvidia && (meta.cudaBytes > 0);
        opts.createShortcuts = !forceNoShortcuts;
        opts.runAtStartup = !forceNoStartup;
        opts.registerWithWindows = !forceNoRegistry;
        opts.launchAfterInstall = false;

        std::wstring err;
        bool ok = wdsetup::SetupEngine::PerformInstallation(selfExe, meta, opts, nullptr, err);
        WriteStdoutUtf8(ok ? (L"INSTALLED_OK: " + opts.targetDir + L"\r\n") : (L"INSTALL_FAILED: " + err + L"\r\n"));
        if (SUCCEEDED(hrCom)) CoUninitialize();
        return ok ? 0 : 4;
    }

    int code = 0;
    {
        SetupWizardWindow wiz(selfExe, std::move(meta));
        if (wiz.Create(hInst)) {
            code = wiz.RunLoop();
        } else {
            code = 1;
        }
    }

    if (SUCCEEDED(hrCom)) CoUninitialize();
    return code;
}
