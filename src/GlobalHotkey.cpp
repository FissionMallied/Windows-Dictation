#include "GlobalHotkey.h"
#include "resource.h"

namespace wd {

HHOOK GlobalHotkey::s_hook = nullptr;
HWND GlobalHotkey::s_notifyHwnd = nullptr;
std::atomic<TriggerMode> GlobalHotkey::s_mode{TriggerMode::HybridBoth};
std::atomic<bool> GlobalHotkey::s_isDictating{false};

bool GlobalHotkey::s_lctrlDown = false;
bool GlobalHotkey::s_rctrlDown = false;
bool GlobalHotkey::s_lshiftDown = false;
bool GlobalHotkey::s_rshiftDown = false;
ULONGLONG GlobalHotkey::s_ctrlDownTick = 0;

DWORD GlobalHotkey::s_activeCtrlVk = 0;
bool GlobalHotkey::s_otherKeyPressedDuringCtrl = false;
ULONGLONG GlobalHotkey::s_lastCtrlTapTick = 0;
DWORD GlobalHotkey::s_lastCtrlTapVk = 0;

bool GlobalHotkey::s_chordActive = false;
ULONGLONG GlobalHotkey::s_chordPressTick = 0;
bool GlobalHotkey::s_chordEnteredHoldMode = false;

bool GlobalHotkey::Install(HWND notifyHwnd, TriggerMode initialMode) {
    Uninstall();
    s_notifyHwnd = notifyHwnd;
    s_mode.store(initialMode);
    s_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &GlobalHotkey::LowLevelKeyboardProc, GetModuleHandleW(nullptr), 0);
    return s_hook != nullptr;
}

void GlobalHotkey::Uninstall() {
    if (s_hook) {
        UnhookWindowsHookEx(s_hook);
        s_hook = nullptr;
    }
    s_notifyHwnd = nullptr;
}

void GlobalHotkey::SetTriggerMode(TriggerMode mode) {
    s_mode.store(mode);
    s_chordActive = false;
    s_lctrlDown = false;
    s_rctrlDown = false;
    s_lshiftDown = false;
    s_rshiftDown = false;
    s_activeCtrlVk = 0;
    s_lastCtrlTapTick = 0;
    s_lastCtrlTapVk = 0;
}

void GlobalHotkey::SetDictationActiveState(bool isDictating) {
    s_isDictating.store(isDictating);
}

LRESULT CALLBACK GlobalHotkey::LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam != 0 && s_notifyHwnd != nullptr) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);

        // Ignore synthetic keystrokes injected by our own TextInjector!
        if ((kb->flags & LLKHF_INJECTED) != 0) {
            return CallNextHookEx(s_hook, nCode, wParam, lParam);
        }

        const bool isKeyDown = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        const bool isKeyUp   = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);
        const DWORD vk = kb->vkCode;
        const TriggerMode mode = s_mode.load();
        const ULONGLONG now = GetTickCount64();

        // Update tracked modifier flags directly from low-level events
        if (vk == VK_LCONTROL) s_lctrlDown = isKeyDown ? true : (isKeyUp ? false : s_lctrlDown);
        else if (vk == VK_RCONTROL) s_rctrlDown = isKeyDown ? true : (isKeyUp ? false : s_rctrlDown);
        else if (vk == VK_CONTROL) {
            if (isKeyDown) s_lctrlDown = true;
            else if (isKeyUp) { s_lctrlDown = false; s_rctrlDown = false; }
        } else if (vk == VK_LSHIFT) s_lshiftDown = isKeyDown ? true : (isKeyUp ? false : s_lshiftDown);
        else if (vk == VK_RSHIFT) s_rshiftDown = isKeyDown ? true : (isKeyUp ? false : s_rshiftDown);
        else if (vk == VK_SHIFT) {
            if (isKeyDown) s_lshiftDown = true;
            else if (isKeyUp) { s_lshiftDown = false; s_rshiftDown = false; }
        }

        // 1. Escape cancels active dictation cleanly
        if (vk == VK_ESCAPE && isKeyDown && s_isDictating.load()) {
            s_chordActive = false;
            PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::CancelDictation), 0);
            return 1; // Swallow Escape so target app doesn't close dialogs while cancelling dictation
        }

        // 2. macOS-style Double-Tap Ctrl (works cleanly with Right Ctrl OR Left Ctrl on laptop keyboards!)
        const bool enableDoubleTapCtrl = (mode == TriggerMode::HybridBoth || mode == TriggerMode::DoubleTapRightCtrl);
        if (enableDoubleTapCtrl) {
            const bool isCtrlVk = (vk == VK_RCONTROL || vk == VK_LCONTROL || vk == VK_CONTROL);
            if (isCtrlVk) {
                if (isKeyDown) {
                    if (s_activeCtrlVk == 0) {
                        s_activeCtrlVk = vk;
                        s_ctrlDownTick = now;
                        s_otherKeyPressedDuringCtrl = false;
                    }
                } else if (isKeyUp) {
                    if (s_activeCtrlVk == vk) {
                        const ULONGLONG tapHoldMs = now - s_ctrlDownTick;
                        s_activeCtrlVk = 0;

                        // Ensure no mouse buttons are held (so Ctrl+Click twice never triggers dictation)
                        const bool mouseDown =
                            ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) ||
                            ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) ||
                            ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0);

                        if (!s_otherKeyPressedDuringCtrl && !mouseDown && tapHoldMs <= 300) {
                            if (s_lastCtrlTapTick != 0 &&
                                s_lastCtrlTapVk == vk &&
                                (now - s_lastCtrlTapTick) <= 420) {
                                s_lastCtrlTapTick = 0;
                                s_lastCtrlTapVk = 0;
                                PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::ToggleDictation), 0);
                            } else {
                                s_lastCtrlTapTick = now;
                                s_lastCtrlTapVk = vk;
                            }
                        } else {
                            s_lastCtrlTapTick = 0;
                            s_lastCtrlTapVk = 0;
                        }
                    }
                }
            } else if (isKeyDown) {
                // Any other key pressed invalidates a bare double-tap Ctrl (e.g. Ctrl+C, Ctrl+V, Ctrl+Z)
                s_otherKeyPressedDuringCtrl = true;
                s_lastCtrlTapTick = 0;
                s_lastCtrlTapVk = 0;
            }
        }

        // 3. Ctrl + Shift + Space (Toggle, Push-to-Talk, or Hybrid)
        const bool enableChord = (mode == TriggerMode::HybridBoth ||
                                  mode == TriggerMode::ChordToggleOnly ||
                                  mode == TriggerMode::ChordHoldOnly);
        if (enableChord) {
            const bool ctrlHeld  = s_lctrlDown || s_rctrlDown || ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0);
            const bool shiftHeld = s_lshiftDown || s_rshiftDown || ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);

            if (vk == VK_SPACE && isKeyDown && ctrlHeld && shiftHeld) {
                s_otherKeyPressedDuringCtrl = true;
                s_lastCtrlTapTick = 0;

                if (!s_chordActive) {
                    s_chordActive = true;
                    s_chordPressTick = now;
                    s_chordEnteredHoldMode = false;

                    if (mode == TriggerMode::ChordToggleOnly) {
                        PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::ToggleDictation), 0);
                    } else if (mode == TriggerMode::ChordHoldOnly) {
                        s_chordEnteredHoldMode = true;
                        PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::StartPushToTalk), 0);
                    } else {
                        // Hybrid mode: if already dictating, tapping immediately stops & commits;
                        // if idle, start immediately—if released < 700ms it stays on as Toggle; if held >= 700ms, releasing commits!
                        if (s_isDictating.load()) {
                            s_chordActive = false;
                            PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::ToggleDictation), 0);
                        } else {
                            PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::StartPushToTalk), 0);
                        }
                    }
                } else if (mode == TriggerMode::HybridBoth && !s_chordEnteredHoldMode && (now - s_chordPressTick) >= 700) {
                    s_chordEnteredHoldMode = true;
                }
                return 1; // Swallow Space while Ctrl+Shift+Space chord is pressed
            }

            if (s_chordActive && isKeyUp && (vk == VK_SPACE || vk == VK_LCONTROL || vk == VK_RCONTROL || vk == VK_CONTROL)) {
                const ULONGLONG heldMs = now - s_chordPressTick;
                s_chordActive = false;

                if (mode == TriggerMode::ChordHoldOnly) {
                    PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::StopPushToTalk), 0);
                } else if (mode == TriggerMode::HybridBoth) {
                    // Held >= 700ms -> Push-to-Talk release commits immediately!
                    // Normal tap < 700ms -> Stays listening hands-free in Toggle mode!
                    if (heldMs >= 700 || s_chordEnteredHoldMode) {
                        PostMessageW(s_notifyHwnd, WM_APP_HOTKEY_EVENT, static_cast<WPARAM>(HotkeyEvent::StopPushToTalk), 0);
                    }
                }
                if (vk == VK_SPACE) return 1;
            }
        }
    }

    return CallNextHookEx(s_hook, nCode, wParam, lParam);
}

} // namespace wd
