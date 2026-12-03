# WinDictate — Offline Neural Speech-to-Text Dictation for Windows

![Platform](https://img.shields.io/badge/Platform-Windows%2010%2F11%20x64-0078D6?style=flat-square)
![Language](https://img.shields.io/badge/C%2B%2B-C%2B%2B20-00599C?style=flat-square)
![IDE](https://img.shields.io/badge/Visual%20Studio-2022%20(v143)-5C2D91?style=flat-square)
![Engine](https://img.shields.io/badge/Engine-whisper.cpp%20v1.9.5%20%2B%20Silero%20VAD%20v6.2-10B981?style=flat-square)
![Offline](https://img.shields.io/badge/Privacy-100%25%20Offline-6366F1?style=flat-square)

**WinDictate** is a native **C++20** Windows utility built in **Visual Studio 2022** that delivers **100% offline, MacBook-grade neural speech-to-text dictation** directly at your cursor in any Windows application.

Powered by **OpenAI Whisper Large-v3-Turbo (`Q5_0`)** and **Silero Neural Voice Activity Detection (v6.2.0)** via [`whisper.cpp`](https://github.com/ggml-org/whisper.cpp), WinDictate combines near-instant **NVIDIA CUDA GPU** inference (~180 ms on 11 s audio, >60× realtime) with a zero-dependency, source-compiled **AVX2 + FMA + F16C + OpenMP** C++ CPU fallback engine.

> For a deep dive into the threading model, WASAPI DSP pipeline, VAD state machine, focus-tracking cursor injector, and self-extracting installer binary format, see **[ARCHITECTURE.md](ARCHITECTURE.md)**.

---

## Key Features

- **System-Wide Dictation Into Any App**: Dictate directly into Notepad, Word, Chrome/Edge/Brave, VS Code, Visual Studio, Slack, Discord, or Windows Terminal. Real-time `EVENT_SYSTEM_FOREGROUND` window tracking remembers your active editor even if you start/stop from WinDictate Studio or the System Tray.
- **macOS-Style Global Shortcuts (`WH_KEYBOARD_LL`)**:
  - **Double-Tap `Ctrl`** (*Left or Right Ctrl* — laptop-friendly) for hands-free continuous dictation.
  - **Quick-Tap `Ctrl + Shift + Space`** (`< 700 ms`) to toggle continuous dictation, or **Hold `Ctrl + Shift + Space`** (`≥ 700 ms`) for Push-to-Talk.
  - **`Escape`** cancels an active dictation session cleanly without typing.
- **Translucent macOS-Style Floating Pill HUD (`FloatingHud`)**:
  - 60 FPS per-pixel alpha layered window (`WS_EX_NOACTIVATE` + `MA_NOACTIVATE`) with a live 16-bar audio waveform, neural speech activity glow, streaming partial transcript preview on GPU, draggable positioning, and non-activating Stop (`■`) / Cancel (`✕`) buttons.
- **Resilient WASAPI Audio Capture & Smart Microphone Diagnostics**:
  - Automatic detection of **Windows 11 Microphone Privacy blocks** and **zero-signal / hardware-muted microphones** with 1-click **`Enable Mic Privacy`** (`ms-settings:privacy-microphone`) and **`Unmute Mic`** actions.
  - Smart default fallback: automatically skips muted or virtual loopback endpoints (e.g., Steam Streaming Microphone) when an unmuted physical microphone is available.
  - Phase-cancellation-proof stereo array downmixing, 12-tap Hann-windowed sinc resampling to 16 kHz, and a 60 Hz high-pass DC/thump filter.
- **Silero Neural VAD v6.2.0 & Anti-Hallucination Pipeline**:
  - Runs 32 ms (512-sample) neural speech frames on a dedicated mutex (never stalled by Whisper inference), maintains a 360 ms pre-roll ring buffer so initial consonants are never clipped, auto-commits sentences on natural pauses, and strips classic Whisper silence hallucinations.
- **Voice Formatting & Editing Commands**:
  - Say **`"new line"`**, **`"new paragraph"`**, or **`"scratch that"`** / **`"undo that"`** (sends exact backspaces to erase the previous phrase).
- **Direct2D + DirectWrite Windows 11 Studio UI & System Tray**:
  - Per-Monitor V2 High-DPI hardware-accelerated dark UI with **Dictation History** (copy, re-type, export `.txt`), **1-Click Offline Model Downloader/Switcher** (native `WinHTTP`), **Offline `.WAV` Transcription**, and **Live Cursor Target** indicator.
- **100% Native Self-Extracting `.exe` Setup Wizard & Uninstaller**:
  - Built in C++20 (`/MT` static CRT) with Direct2D UI, Windows `Cabinet.lib` (`XPRESS_HUFF`) 16 MB chunk compression, 64-bit FNV-1a integrity verification, Start Menu/Desktop shortcuts, and Windows Installed Apps registration—zero third-party installer frameworks required.

---

## Verified Benchmarks

Measured with `WinDictate.exe --self-test` on `jfk.wav` (11.00 s speech clip) using **Whisper Large-v3-Turbo (`ggml-large-v3-turbo-q5_0.bin`)**:

| Compute Backend | Hardware | Inference Time | Realtime Speedup |
| :--- | :--- | :---: | :---: |
| **CUDA GPU Plugin (`cuda\`)** | NVIDIA GeForce RTX 3070 Laptop GPU (8 GB VRAM) | **181.3 ms** | **60.7× realtime** |
| **Native Source-Built CPU (`whisper.vcxproj`)** | AMD Ryzen 7 5800H (AVX2 + FMA + OpenMP, 8 threads) | **5,323.3 ms** | **2.1× realtime** |

---

## Shortcuts & Voice Commands

### Dictation Triggers

| Shortcut | Behavior (Default Hybrid Mode) |
| :--- | :--- |
| **Double-Tap `Ctrl`** (Left or Right) | Starts or stops continuous hands-free dictation |
| **Quick-Tap `Ctrl + Shift + Space`** | Toggles continuous hands-free dictation on/off |
| **Hold `Ctrl + Shift + Space`** (`≥ 700 ms`) | Push-to-Talk: speak while holding, release to transcribe & type |
| **`Esc`** | Cancels active dictation without injecting text |

*(Trigger mode can be switched in **Settings & Shortcuts** between Hybrid, Double-Tap Ctrl Only, Chord Toggle Only, and Chord Push-to-Talk Only.)*

### Voice Commands

| Spoken Phrase | Action |
| :--- | :--- |
| `"new line"` / `"next line"` | Inserts a line break (`Enter` / `\n`) — works standalone or inline |
| `"new paragraph"` / `"next paragraph"` | Inserts a blank line (`\n\n`) — works standalone or inline |
| `"scratch that"` / `"delete that"` / `"undo that"` | Undoes the most recently injected utterance via Backspace |

---

## Getting Started (Build from Source)

### Prerequisites

- **Windows 10 / 11 (x64)**
- **Visual Studio 2022** with the **Desktop development with C++** workload (`v143` toolset + Windows 10/11 SDK)
- **Git** (with submodule support)

### 1. Clone the Repository

`whisper.cpp` (pinned at `v1.9.5`) is included as a Git submodule under `third_party/whisper.cpp`:

```powershell
git clone --recursive https://github.com/FissionMallied/Windows-Dictation.git
cd Windows-Dictation
```

*(If you already cloned without `--recursive`, initialize the submodule with `git submodule update --init --recursive`.)*

### 2. Compile the Solution

**Option A — Visual Studio 2022 IDE:**
1. Open **`WinDictate.sln`** in Visual Studio 2022.
2. Select **`Release`** (recommended for AVX2/OpenMP real-time performance) and **`x64`**.
3. Press **`Ctrl + Shift + B`** to build all 4 projects (`whisper`, `WinDictate`, `WinDictateUninstall`, `WinDictateSetup`), or **`F5`** to build and launch.

**Option B — PowerShell / MSBuild:**

```powershell
& "C:\Program Files\Microsoft Visual Studio\2022\Community\MSBuild\Current\Bin\MSBuild.exe" `
  ".\WinDictate.sln" /p:Configuration=Release /p:Platform=x64 /m /v:minimal
```

Or simply run **`Run-WinDictate.cmd`**, which compiles `Release|x64` if needed and launches `WinDictate.exe`.

### 3. Download Offline Speech Models

Large `.bin` model weights are excluded from Git. You have two easy ways to get them:

1. **In-App (Recommended)**: Launch `WinDictate.exe`, open the **Models & GPU** tab, and click **Download** on any model (`Large-v3-Turbo Q5_0`, `Large-v3-Turbo Q8_0`, `Small.en Q5_1`, or `Base.en`). WinDictate automatically downloads both the Whisper model and **Silero Neural VAD v6.2.0** (`ggml-silero-v6.2.0.bin`) into `models\` over native Windows `WinHTTP`.
2. **CLI / Script (PowerShell)**:
   ```powershell
   mkdir models -Force | Out-Null
   Invoke-WebRequest -Uri "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-turbo-q5_0.bin" -OutFile "models\ggml-large-v3-turbo-q5_0.bin"
   Invoke-WebRequest -Uri "https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v6.2.0.bin" -OutFile "models\ggml-silero-v6.2.0.bin"
   ```

### 4. Optional: Enable NVIDIA CUDA GPU Acceleration

WinDictate runs 100% out-of-the-box on CPU via `whisper.vcxproj` (AVX2 + FMA + OpenMP). To enable ~180 ms NVIDIA RTX GPU acceleration without recompiling CUDA kernels locally:

1. Place the prebuilt `whisper.cpp` CUDA 11.8/12.x Windows x64 runtime DLLs (`whisper.dll`, `ggml.dll`, `ggml-base.dll`, `ggml-cuda.dll`, `ggml-cpu-*.dll`, `cudart64_*.dll`, `cublas64_*.dll`, `cublasLt64_*.dll`) inside a `cuda\` folder next to `WinDictate.exe` (or in the project root).
2. `SpeechEngine` automatically detects `nvcuda.dll` + `cuda\ggml-cuda.dll` at runtime and accelerates inference on your GPU with seamless fallback to native CPU if unavailable.

---

## Command-Line Interface

```powershell
# Launch GUI minimized to System Tray (used for Windows Login auto-start)
.\build\bin\Release\WinDictate.exe --tray

# Run automated microphone privacy check + GPU & CPU transcription benchmark
.\build\bin\Release\WinDictate.exe --self-test

# Transcribe any WAV file (8/16/24/32-bit PCM or IEEE Float32, any sample rate) to stdout
.\build\bin\Release\WinDictate.exe --transcribe "path\to\audio.wav"
```

---

## Building & Using the Standalone Setup Installer (`WinDictate-Setup.exe`)

Run **`Build-Installer.cmd`** after placing your desired `models\` (and optional `cuda\` DLLs):

```powershell
.\Build-Installer.cmd
```

This compiles `WinDictate.sln` (`Release|x64`) and runs `WinDictateSetupStub.exe --pack` to create a single self-extracting **`WinDictate-Setup.exe`** containing:
- `WinDictate.exe` + `Uninstall.exe` + official Visual C++ 2022 CRT & OpenMP redistributables (`vcruntime140*.dll`, `msvcp140.dll`, `concrt140.dll`, `vcomp140.dll`)
- Bundled offline models (`ggml-large-v3-turbo-q5_0.bin`, `ggml-silero-v6.2.0.bin`) and sample test audio (`samples\jfk.wav`)
- Optional toggleable NVIDIA CUDA GPU runtime (auto-detected on NVIDIA PCs)

### Installer CLI Options

```powershell
# Interactive Windows 11 Dark Direct2D Setup Wizard
.\WinDictate-Setup.exe

# Silent install into %LOCALAPPDATA%\Programs\WinDictate
.\WinDictate-Setup.exe --silent

# Custom flags:
#   --dir="C:\Custom\Path"   Custom installation directory
#   --no-cuda                Skip NVIDIA CUDA GPU runtime (~995 MB)
#   --no-shortcuts           Skip Desktop and Start Menu shortcuts
#   --no-startup             Do not add Windows Login startup entry
#   --portable               Extract standalone folder without registry/shortcut changes
```

---

## Troubleshooting

- **Microphone audio is not detected**:
  1. Ensure **Windows Settings → Privacy & security → Microphone** has both **"Microphone access"** and **"Let desktop apps access your microphone"** turned **ON** (WinDictate displays an orange **`Enable Mic Privacy`** banner automatically if this is turned off).
  2. Check if your default microphone is muted (WinDictate flags `[MUTED]` devices in **Settings & Shortcuts** and provides a 1-click **`Unmute Mic`** button).
- **Typing into an Administrator (Elevated) window**:
  - Windows User Interface Privilege Isolation (UIPI) blocks standard-privilege `SendInput` to elevated apps (such as an Admin PowerShell or Admin Visual Studio). WinDictate detects this automatically, copies the transcribed text to your clipboard, and prompts you to press `Ctrl+V`—or run WinDictate as Administrator when dictating into elevated apps.

---

## Repository Structure

```text
WinDictate/
├── WinDictate.sln                 # Visual Studio 2022 solution (4 projects)
├── WinDictate.vcxproj             # Main C++20 Direct2D/WASAPI application
├── whisper.vcxproj                # Native AVX2 + FMA + OpenMP whisper.cpp static library
├── WinDictateSetup.vcxproj        # Static /MT Direct2D Setup Wizard & archive packer
├── WinDictateUninstall.vcxproj    # Static /MT Windows Installed Apps uninstaller
├── Build-Installer.cmd            # One-click Release build & WinDictate-Setup.exe packager
├── Run-WinDictate.cmd             # Quick build & launch helper
├── app.manifest                   # Per-Monitor V2 DPI & Common Controls v6 manifest
├── ARCHITECTURE.md                # Full technical architecture & subsystem design
├── src/
│   ├── main.cpp                   # Entry point, single-instance mutex, CLI modes
│   ├── MainWindow.{h,cpp}         # Direct2D Studio UI, Tray icon, WinEvent cursor tracker
│   ├── FloatingHud.{h,cpp}        # 60 FPS GDI+ layered macOS-style microphone pill HUD
│   ├── AudioCapture.{h,cpp}       # WASAPI capture, privacy/mute diagnostics, DSP filter
│   ├── SpeechEngine.{h,cpp}       # Silero VAD segmentation, dual CUDA/CPU Whisper engine
│   ├── GlobalHotkey.{h,cpp}       # WH_KEYBOARD_LL Double-Tap Ctrl & Hybrid chord hook
│   ├── TextInjector.{h,cpp}       # Focus restoration, paced SendInput Unicode & Clipboard paste
│   ├── ModelManager.{h,cpp}       # Offline model catalog & async WinHTTP downloader
│   ├── Settings.{h,cpp}           # Portable/installed path resolution & INI persistence
│   ├── WavUtils.{h,cpp}           # RIFF WAV decoder, sinc resampler, in-memory chimes
│   ├── AppIconGenerator.{h,cpp}   # Dynamic vector tray/window icon renderer
│   └── generated/ggml-version.h   # Static ggml version metadata for MSBuild
├── installer/
│   ├── SetupMain.cpp              # Direct2D Setup Wizard UI, --pack & --silent modes
│   ├── SetupArchive.{h,cpp}       # 16 MB XPRESS_HUFF self-extracting archive & registry engine
│   ├── Uninstall.cpp              # Safe uninstaller with deferred self-cleanup
│   └── Installer.rc               # Setup & uninstaller resources/version info
└── third_party/
    └── whisper.cpp/               # Git submodule pinned at ggml-org/whisper.cpp v1.9.5
```

---

## License & Acknowledgments

- Built on **[`whisper.cpp`](https://github.com/ggml-org/whisper.cpp)** and **`ggml`** by Georgi Gerganov and contributors.
- Speech recognition powered by **OpenAI Whisper** (`large-v3-turbo`, `small.en`, `base.en`) and **Silero VAD v6.2.0**.
