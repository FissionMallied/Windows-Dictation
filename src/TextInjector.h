#pragma once

#include "Settings.h"
#include <windows.h>
#include <string>

namespace wd {

enum class InjectStatus {
    Success = 0,
    EmptyText,
    NoTargetWindow,
    BlockedByAdminWindow // Target foreground window is running Elevated (UIPI blocked SendInput)
};

class TextInjector {
public:
    // Resets inter-utterance spacing at the start of a fresh dictation session.
    void ResetSessionState();

    // Restores focus to targetExternalHwnd if needed and injects UTF-16 text at the active cursor.
    InjectStatus InjectText(const std::wstring& text,
                            InjectionMode mode,
                            bool prependSpaceIfContinuation,
                            HWND targetExternalHwnd = nullptr);

    // Sends backspaces to undo the most recently injected utterance ("scratch that" voice command).
    bool UndoLastUtterance(HWND targetExternalHwnd = nullptr);

    // Copies text to the Windows Clipboard.
    static bool CopyToClipboard(HWND ownerHwnd, const std::wstring& text);

    // Restores foreground focus to a target external editor window without stealing permanent thread attachment.
    static bool FocusExternalWindow(HWND targetHwnd);

private:
    static void WaitForAndReleaseModifiers(int maxWaitMs = 550);
    static InjectStatus SendUnicodeKeystrokes(const std::wstring& text, size_t& outBackspacesNeeded);
    static InjectStatus PasteViaClipboardWithRestore(const std::wstring& text);

    bool m_hasInjectedInSession = false;
    bool m_lastEndedWithNewline = false;
    size_t m_lastBackspaceCount = 0;
};

} // namespace wd
