#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <filesystem>
#include <string>
#include <algorithm>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "user32.lib")

namespace fs = std::filesystem;

namespace {

void StopRunningWinDictate() {
    // 1. Politely ask main Studio window to exit cleanly
    HWND hwnd = FindWindowW(L"WinDictateStudioWindowClass", nullptr);
    if (hwnd) {
        PostMessageW(hwnd, WM_COMMAND, 2005 /*ID_TRAY_EXIT*/, 0);
        for (int i = 0; i < 20; ++i) {
            if (!FindWindowW(L"WinDictateStudioWindowClass", nullptr)) break;
            Sleep(60);
        }
    }

    // 2. Ensure no background WinDictate.exe process holds DLL locks
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W pe = {};
        pe.dwSize = sizeof(pe);
        if (Process32FirstW(snap, &pe)) {
            do {
                if (_wcsicmp(pe.szExeFile, L"WinDictate.exe") == 0) {
                    HANDLE hProc = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
                    if (hProc) {
                        TerminateProcess(hProc, 0);
                        WaitForSingleObject(hProc, 1500);
                        CloseHandle(hProc);
                    }
                }
            } while (Process32NextW(snap, &pe));
        }
        CloseHandle(snap);
    }
}

fs::path GetKnownFolder(REFKNOWNFOLDERID rfid) {
    PWSTR pszPath = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(rfid, 0, nullptr, &pszPath)) && pszPath) {
        out = pszPath;
        CoTaskMemFree(pszPath);
    }
    return out;
}

void RemoveShortcutsAndRegistry() {
    std::error_code ec;

    // Desktop shortcut
    fs::path desktop = GetKnownFolder(FOLDERID_Desktop);
    if (!desktop.empty()) {
        fs::remove(desktop / L"WinDictate.lnk", ec);
    }

    // Start Menu folder
    fs::path programs = GetKnownFolder(FOLDERID_Programs);
    if (!programs.empty()) {
        fs::remove_all(programs / L"WinDictate", ec);
    }

    // Startup Run key
    HKEY hRun = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                      0, KEY_SET_VALUE, &hRun) == ERROR_SUCCESS) {
        RegDeleteValueW(hRun, L"WinDictate");
        RegCloseKey(hRun);
    }

    // Windows Installed Apps Uninstall key
    RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WinDictate");
}

} // namespace

int WINAPI wWinMain(HINSTANCE /*hInst*/, HINSTANCE /*hPrev*/, PWSTR /*cmdLine*/, int /*show*/) {
    bool silent = false;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv) {
        for (int i = 1; i < argc; ++i) {
            std::wstring a = argv[i];
            if (a == L"--silent" || a == L"/S" || a == L"/s") {
                silent = true;
            }
        }
        LocalFree(argv);
    }

    wchar_t selfBuf[MAX_PATH * 2] = {};
    GetModuleFileNameW(nullptr, selfBuf, static_cast<DWORD>(std::size(selfBuf)));
    const fs::path selfExe(selfBuf);
    const fs::path installDir = selfExe.parent_path();

    // Safety guard: verify this folder actually holds a WinDictate installation
    std::error_code ec;
    if (!fs::exists(installDir / L"WinDictate.exe", ec)) {
        if (!silent) {
            MessageBoxW(nullptr,
                        L"WinDictate.exe was not found in this directory. Aborting uninstallation for safety.",
                        L"WinDictate Uninstaller", MB_ICONWARNING | MB_OK);
        }
        return 1;
    }

    if (!silent) {
        int ans = MessageBoxW(
            nullptr,
            L"Are you sure you want to uninstall WinDictate and its offline speech models from your computer?",
            L"Uninstall WinDictate",
            MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2);
        if (ans != IDYES) {
            return 0;
        }
    }

    StopRunningWinDictate();
    RemoveShortcutsAndRegistry();

    // Remove all files & subdirectories except the running Uninstall.exe itself
    for (const auto& entry : fs::directory_iterator(installDir, ec)) {
        if (_wcsicmp(entry.path().filename().c_str(), selfExe.filename().c_str()) == 0) {
            continue;
        }
        fs::remove_all(entry.path(), ec);
    }

    if (!silent) {
        MessageBoxW(nullptr,
                    L"WinDictate has been completely uninstalled from your computer.",
                    L"Uninstall Complete", MB_ICONINFORMATION | MB_OK);
    }

    // Schedule detached self-cleanup of Uninstall.exe and empty installDir
    std::wstring cmd = L"cmd.exe /c ping 127.0.0.1 -n 2 > nul & del /f /q \"" +
                       selfExe.wstring() + L"\" & rmdir \"" + installDir.wstring() + L"\"";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};
    std::wstring mutableCmd = cmd;
    if (CreateProcessW(nullptr, mutableCmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, L"C:\\Windows\\System32", &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }

    return 0;
}
