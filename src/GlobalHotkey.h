#pragma once

#include "Settings.h"
#include <windows.h>
#include <atomic>

namespace wd {

enum class HotkeyEvent : WPARAM {
    ToggleDictation = 1,
    StartPushToTalk = 2,
    StopPushToTalk  = 3,
    CancelDictation = 4
};

// Installs a lightweight low-level keyboard hook (WH_KEYBOARD_LL) on the UI thread
// supporting macOS-style Double-Tap Ctrl (Right or Left Ctrl), Hybrid Ctrl+Shift+Space (Tap Toggle / Hold Push-to-Talk),
// and Escape to cancel active dictation.
class GlobalHotkey {
public:
    static bool Install(HWND notifyHwnd, TriggerMode initialMode);
    static void Uninstall();

    static void SetTriggerMode(TriggerMode mode);
    static void SetDictationActiveState(bool isDictating);

private:
    static LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);

    static HHOOK s_hook;
    static HWND s_notifyHwnd;
    static std::atomic<TriggerMode> s_mode;
    static std::atomic<bool> s_isDictating;

    // Hook-tracked modifier state
    static bool s_lctrlDown;
    static bool s_rctrlDown;
    static bool s_lshiftDown;
    static bool s_rshiftDown;
    static ULONGLONG s_ctrlDownTick;

    // Double-tap Ctrl tracking (supports both Right Ctrl and Left Ctrl for laptops without Right Ctrl)
    static DWORD s_activeCtrlVk;
    static bool s_otherKeyPressedDuringCtrl;
    static ULONGLONG s_lastCtrlTapTick;
    static DWORD s_lastCtrlTapVk;

    // Ctrl+Shift+Space chord tracking
    static bool s_chordActive;
    static ULONGLONG s_chordPressTick;
    static bool s_chordEnteredHoldMode;
};

} // namespace wd
