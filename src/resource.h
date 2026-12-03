#pragma once

// Icons & Manifest
#define IDI_APP_ICON                101

// Custom Application Window Messages (WM_APP + N)
#define WM_APP_TRAY_CALLBACK        (WM_APP + 1)
#define WM_APP_HOTKEY_EVENT         (WM_APP + 2)
#define WM_APP_TRANSCRIPTION_READY  (WM_APP + 3)
#define WM_APP_PARTIAL_PREVIEW      (WM_APP + 4)
#define WM_APP_ENGINE_STATUS        (WM_APP + 5)
#define WM_APP_MODEL_DL_PROGRESS    (WM_APP + 6)
#define WM_APP_MODEL_DL_DONE        (WM_APP + 7)
#define WM_APP_AUDIO_LEVEL          (WM_APP + 8)
#define WM_APP_HUD_ACTION           (WM_APP + 9)
#define WM_APP_SHOW_STUDIO          (WM_APP + 10)

// Tray Context Menu Command IDs
#define ID_TRAY_TOGGLE_DICTATE      2001
#define ID_TRAY_OPEN_STUDIO         2002
#define ID_TRAY_TRANSCRIBE_FILE     2003
#define ID_TRAY_TOGGLE_HUD          2004
#define ID_TRAY_EXIT                2005
