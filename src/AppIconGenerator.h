#pragma once

#include <windows.h>

namespace wd {

// Generates crisp, high-DPI 32-bit ARGB HICON handles at runtime for the System Tray
// and Window caption (Indigo gradient when idle, glowing Coral/Crimson when actively dictating).
class AppIconGenerator {
public:
    static HICON CreateMicrophoneIcon(int sizePx, bool isRecording);
};

} // namespace wd
