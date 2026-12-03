#include "TextInjector.h"
#include <vector>
#include <thread>
#include <chrono>

namespace wd {

void TextInjector::ResetSessionState() {
    m_hasInjectedInSession = false;
    m_lastEndedWithNewline = false;
    m_lastBackspaceCount = 0;
}

bool TextInjector::FocusExternalWindow(HWND targetHwnd) {
    if (!targetHwnd || !IsWindow(targetHwnd)) return false;

    if (IsIconic(targetHwnd)) {
        ShowWindow(targetHwnd, SW_RESTORE);
    }

    HWND curFg = GetForegroundWindow();
    if (curFg == targetHwnd) {
        return true;
    }

    const DWORD curTid = GetCurrentThreadId();
    const DWORD fgTid = curFg ? GetWindowThreadProcessId(curFg, nullptr) : 0;
    const DWORD targetTid = GetWindowThreadProcessId(targetHwnd, nullptr);

    bool attachedFg = false;
    bool attachedTarget = false;
    if (fgTid != 0 && fgTid != curTid) {
        attachedFg = (AttachThreadInput(curTid, fgTid, TRUE) != FALSE);
    }
    if (targetTid != 0 && targetTid != curTid && targetTid != fgTid) {
        attachedTarget = (AttachThreadInput(curTid, targetTid, TRUE) != FALSE);
    }

    BringWindowToTop(targetHwnd);
    SetForegroundWindow(targetHwnd);
    if (GetForegroundWindow() != targetHwnd) {
        SwitchToThisWindow(targetHwnd, TRUE);
    }

    if (attachedTarget) AttachThreadInput(curTid, targetTid, FALSE);
    if (attachedFg) AttachThreadInput(curTid, fgTid, FALSE);

    // Wait up to 120ms for window activation transition (GetForegroundWindow() can transiently be NULL mid-switch)
    for (int i = 0; i < 8; ++i) {
        if (GetForegroundWindow() == targetHwnd) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    return GetForegroundWindow() == targetHwnd;
}

void TextInjector::WaitForAndReleaseModifiers(int maxWaitMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(maxWaitMs);
    while (std::chrono::steady_clock::now() < deadline) {
        const bool ctrlDown  = ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_LCONTROL) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_RCONTROL) & 0x8000) != 0);
        const bool shiftDown = ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_LSHIFT) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_RSHIFT) & 0x8000) != 0);
        const bool altDown   = ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_LMENU) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_RMENU) & 0x8000) != 0);
        const bool winDown   = ((GetAsyncKeyState(VK_LWIN) & 0x8000) != 0) ||
                               ((GetAsyncKeyState(VK_RWIN) & 0x8000) != 0);
        if (!ctrlDown && !shiftDown && !altDown && !winDown) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
    }

    // Safety release: if a modifier key is still down, send synthetic KEYUP so target app doesn't trigger Ctrl+<key>
    std::vector<INPUT> rel;
    auto releaseIfDown = [&](WORD vk, bool extended) {
        if ((GetAsyncKeyState(vk) & 0x8000) != 0) {
            INPUT up = {};
            up.type = INPUT_KEYBOARD;
            up.ki.wVk = vk;
            up.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
            up.ki.dwFlags = KEYEVENTF_KEYUP | (extended ? KEYEVENTF_EXTENDEDKEY : 0);
            rel.push_back(up);
        }
    };
    releaseIfDown(VK_LCONTROL, false);
    releaseIfDown(VK_RCONTROL, true);
    releaseIfDown(VK_LSHIFT, false);
    releaseIfDown(VK_RSHIFT, false);
    releaseIfDown(VK_LMENU, false);
    releaseIfDown(VK_RMENU, true);
    if (!rel.empty()) {
        SendInput(static_cast<UINT>(rel.size()), rel.data(), sizeof(INPUT));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

InjectStatus TextInjector::InjectText(const std::wstring& text,
                                      InjectionMode mode,
                                      bool prependSpaceIfContinuation,
                                      HWND targetExternalHwnd) {
    if (text.empty()) return InjectStatus::EmptyText;

    if (targetExternalHwnd && IsWindow(targetExternalHwnd)) {
        FocusExternalWindow(targetExternalHwnd);
    }

    // If Windows is mid-transition (GetForegroundWindow() transiently NULL), wait up to 90ms
    HWND activeFg = GetForegroundWindow();
    for (int retry = 0; !activeFg && retry < 6; ++retry) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        activeFg = GetForegroundWindow();
    }

    DWORD fgPid = 0;
    if (activeFg) {
        GetWindowThreadProcessId(activeFg, &fgPid);
    }
    const bool externalIsForeground = (activeFg != nullptr && fgPid != GetCurrentProcessId());

    std::wstring payload = text;
    if (prependSpaceIfContinuation &&
        m_hasInjectedInSession &&
        !m_lastEndedWithNewline &&
        payload[0] != L' ' &&
        payload[0] != L'\n' &&
        payload[0] != L'\r') {
        payload.insert(payload.begin(), L' ');
    }

    if (!externalIsForeground) {
        // Fallback if Windows ForegroundLockTimeout prevented switching away from Studio (or headless desktop):
        // deliver WM_CHAR directly to the focused/caret child control of targetExternalHwnd!
        if (targetExternalHwnd && IsWindow(targetExternalHwnd)) {
            DWORD targetTid = GetWindowThreadProcessId(targetExternalHwnd, nullptr);
            GUITHREADINFO gti = {};
            gti.cbSize = sizeof(gti);
            HWND destCtrl = targetExternalHwnd;
            if (targetTid != 0 && GetGUIThreadInfo(targetTid, &gti)) {
                if (gti.hwndCaret && IsWindow(gti.hwndCaret)) destCtrl = gti.hwndCaret;
                else if (gti.hwndFocus && IsWindow(gti.hwndFocus)) destCtrl = gti.hwndFocus;
            }
            if (destCtrl == targetExternalHwnd) {
                HWND child = GetWindow(targetExternalHwnd, GW_CHILD);
                if (child && IsWindowVisible(child)) destCtrl = child;
            }

            size_t posted = 0;
            size_t bsCount = 0;
            for (wchar_t ch : payload) {
                if (ch == L'\r') continue;
                const WPARAM wp = (ch == L'\n') ? L'\r' : static_cast<WPARAM>(ch);
                if (PostMessageW(destCtrl, WM_CHAR, wp, 1)) {
                    ++posted;
                    if (!(ch >= 0xDC00 && ch <= 0xDFFF)) ++bsCount;
                }
            }
            if (posted > 0) {
                m_hasInjectedInSession = true;
                m_lastEndedWithNewline = (!payload.empty() && (payload.back() == L'\n' || payload.back() == L'\r'));
                m_lastBackspaceCount = bsCount;
                return InjectStatus::Success;
            }
            return InjectStatus::BlockedByAdminWindow;
        }
        return InjectStatus::NoTargetWindow;
    }

    WaitForAndReleaseModifiers(550);

    InjectStatus status = InjectStatus::Success;
    size_t backspaces = 0;

    if (mode == InjectionMode::ClipboardPaste) {
        status = PasteViaClipboardWithRestore(payload);
        for (wchar_t ch : payload) {
            if (ch == L'\r') continue;
            if (ch >= 0xDC00 && ch <= 0xDFFF) continue;
            ++backspaces;
        }
    } else {
        status = SendUnicodeKeystrokes(payload, backspaces);
    }

    if (status == InjectStatus::Success) {
        m_hasInjectedInSession = true;
        m_lastEndedWithNewline = (!payload.empty() && (payload.back() == L'\n' || payload.back() == L'\r'));
        m_lastBackspaceCount = backspaces;
    }
    return status;
}

bool TextInjector::UndoLastUtterance(HWND targetExternalHwnd) {
    if (m_lastBackspaceCount == 0) return false;
    if (targetExternalHwnd && IsWindow(targetExternalHwnd)) {
        FocusExternalWindow(targetExternalHwnd);
    }
    WaitForAndReleaseModifiers(300);

    const WORD bsScan = static_cast<WORD>(MapVirtualKeyW(VK_BACK, MAPVK_VK_TO_VSC));
    UINT totalSent = 0;
    for (size_t i = 0; i < m_lastBackspaceCount; ++i) {
        INPUT pair[2] = {};
        pair[0].type = INPUT_KEYBOARD;
        pair[0].ki.wVk = VK_BACK;
        pair[0].ki.wScan = bsScan;

        pair[1] = pair[0];
        pair[1].ki.dwFlags = KEYEVENTF_KEYUP;

        totalSent += SendInput(2, pair, sizeof(INPUT));
        if ((i & 7) == 7) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    m_lastBackspaceCount = 0;
    return totalSent > 0;
}

InjectStatus TextInjector::SendUnicodeKeystrokes(const std::wstring& text, size_t& outBackspacesNeeded) {
    outBackspacesNeeded = 0;
    std::vector<INPUT> batch;
    batch.reserve(16);

    const WORD enterScan = static_cast<WORD>(MapVirtualKeyW(VK_RETURN, MAPVK_VK_TO_VSC));
    const bool needsPacing = (text.size() > 6);

    auto flushBatch = [&]() -> InjectStatus {
        if (batch.empty()) return InjectStatus::Success;
        SetLastError(0);
        UINT sent = SendInput(static_cast<UINT>(batch.size()), batch.data(), sizeof(INPUT));
        batch.clear();
        if (sent == 0) {
            return InjectStatus::BlockedByAdminWindow;
        }
        return InjectStatus::Success;
    };

    for (size_t i = 0; i < text.size(); ++i) {
        wchar_t ch = text[i];
        if (ch == L'\r') continue;

        if (ch == L'\n') {
            INPUT down = {};
            down.type = INPUT_KEYBOARD;
            down.ki.wVk = VK_RETURN;
            down.ki.wScan = enterScan;

            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_KEYUP;

            batch.push_back(down);
            batch.push_back(up);
            ++outBackspacesNeeded;
        } else if (ch >= 0xD800 && ch <= 0xDBFF && (i + 1) < text.size() &&
                   text[i + 1] >= 0xDC00 && text[i + 1] <= 0xDFFF) {
            // Keep UTF-16 surrogate pair together atomically
            const wchar_t low = text[++i];
            INPUT ev[4] = {};
            ev[0].type = INPUT_KEYBOARD; ev[0].ki.wScan = static_cast<WORD>(ch);  ev[0].ki.dwFlags = KEYEVENTF_UNICODE;
            ev[1].type = INPUT_KEYBOARD; ev[1].ki.wScan = static_cast<WORD>(low); ev[1].ki.dwFlags = KEYEVENTF_UNICODE;
            ev[2] = ev[0]; ev[2].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            ev[3] = ev[1]; ev[3].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
            for (const auto& e : ev) batch.push_back(e);
            ++outBackspacesNeeded;
        } else {
            INPUT down = {};
            down.type = INPUT_KEYBOARD;
            down.ki.wVk = 0;
            down.ki.wScan = static_cast<WORD>(ch);
            down.ki.dwFlags = KEYEVENTF_UNICODE;

            INPUT up = down;
            up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;

            batch.push_back(down);
            batch.push_back(up);
            ++outBackspacesNeeded;
        }

        // Flush every 2 characters (4 events) so WinUI3 Notepad, Chromium, and Electron never drop bursts
        if (batch.size() >= 4) {
            InjectStatus st = flushBatch();
            if (st != InjectStatus::Success) return st;
            if (needsPacing) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
    }

    return flushBatch();
}

bool TextInjector::CopyToClipboard(HWND ownerHwnd, const std::wstring& text) {
    bool opened = false;
    for (int retry = 0; retry < 5; ++retry) {
        if (OpenClipboard(ownerHwnd)) {
            opened = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    if (!opened) return false;

    EmptyClipboard();
    const size_t byteLen = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, byteLen);
    if (!hMem) {
        CloseClipboard();
        return false;
    }

    void* ptr = GlobalLock(hMem);
    if (ptr) {
        memcpy(ptr, text.c_str(), byteLen);
        GlobalUnlock(hMem);
    }

    HANDLE res = SetClipboardData(CF_UNICODETEXT, hMem);
    CloseClipboard();
    if (!res) {
        GlobalFree(hMem);
        return false;
    }
    return true;
}

InjectStatus TextInjector::PasteViaClipboardWithRestore(const std::wstring& text) {
    // Save existing Unicode clipboard text if present
    std::wstring savedText;
    bool hadSavedText = false;

    if (OpenClipboard(nullptr)) {
        if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            HANDLE hOld = GetClipboardData(CF_UNICODETEXT);
            if (hOld) {
                const wchar_t* wptr = static_cast<const wchar_t*>(GlobalLock(hOld));
                if (wptr) {
                    savedText = wptr;
                    hadSavedText = true;
                    GlobalUnlock(hOld);
                }
            }
        }
        CloseClipboard();
    }

    if (!CopyToClipboard(nullptr, text)) {
        return InjectStatus::BlockedByAdminWindow;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(15));

    const WORD ctrlScan = static_cast<WORD>(MapVirtualKeyW(VK_LCONTROL, MAPVK_VK_TO_VSC));
    const WORD vScan    = static_cast<WORD>(MapVirtualKeyW('V', MAPVK_VK_TO_VSC));

    // Step 1: Press Left Ctrl
    INPUT ctrlDown = {};
    ctrlDown.type = INPUT_KEYBOARD;
    ctrlDown.ki.wVk = VK_LCONTROL;
    ctrlDown.ki.wScan = ctrlScan;
    if (SendInput(1, &ctrlDown, sizeof(INPUT)) == 0) {
        // Leave dictated text on clipboard so user can press Ctrl+V into the elevated window!
        return InjectStatus::BlockedByAdminWindow;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(8));

    // Step 2: Tap 'V'
    INPUT vTap[2] = {};
    vTap[0].type = INPUT_KEYBOARD;
    vTap[0].ki.wVk = 'V';
    vTap[0].ki.wScan = vScan;
    vTap[1] = vTap[0];
    vTap[1].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(2, vTap, sizeof(INPUT));

    std::this_thread::sleep_for(std::chrono::milliseconds(8));

    // Step 3: Release Left Ctrl
    INPUT ctrlUp = ctrlDown;
    ctrlUp.ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(1, &ctrlUp, sizeof(INPUT));

    // Give target app 140ms to complete WM_PASTE (including Electron/Web/Word) before restoring clipboard
    std::this_thread::sleep_for(std::chrono::milliseconds(140));

    if (hadSavedText) {
        CopyToClipboard(nullptr, savedText);
    }
    return InjectStatus::Success;
}

} // namespace wd
