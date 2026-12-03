# WinDictate Architecture

This document describes the internal architecture, threading and synchronization model, audio/neural processing pipeline, cursor injection mechanics, UI rendering layer, and self-extracting installer format of **WinDictate**.

---

## 1. Design Goals & Principles

1. **100% Offline & Privacy-First**: All audio capture, Voice Activity Detection (Silero VAD v6.2.0), and speech-to-text inference (Whisper Large-v3-Turbo via `whisper.cpp`) run locally with zero telemetry or cloud API calls. Network access (`WinHTTP`) is used strictly when the user explicitly clicks **Download** on a model in the UI.
2. **Zero-Dependency Native Windows C++20**: Built directly in Visual Studio 2022 (`v143` toolset) against standard Windows 10/11 system APIs (`WASAPI`, `Direct2D`, `DirectWrite`, `GDI+`, `DWM`, `WinHTTP`, `Cabinet.lib`). No Electron, Python runtime, Qt, or external installer frameworks.
3. **Never Lose Focus or Keystrokes**: The floating microphone pill never activates (`WS_EX_NOACTIVATE` + `MA_NOACTIVATE`), foreground application tracking filters out shell surfaces, and text injection uses paced Unicode keystrokes with multi-tier fallbacks.
4. **Dual-Backend Compute Portability**: Automatically accelerates Whisper on NVIDIA GPUs via a dynamically loaded CUDA plugin (`cuda\`) when available, and seamlessly runs on a 100% source-compiled AVX2 + FMA + F16C + BMI2 + OpenMP CPU static library (`whisper.vcxproj`) on any x64 PC.

---

## 2. Solution & Build Topology

`WinDictate.sln` orchestrates four native x64 Visual Studio projects:

```mermaid
flowchart TD
    Sln["WinDictate.sln (Visual Studio 2022 • x64)"]
    Whisper["whisper.vcxproj\nStatic Library (/MD, /openmp, /arch:AVX2)\nwhisper.cpp v1.9.5 + ggml + Llamafile SGEMM"]
    App["WinDictate.vcxproj\nWindows C++20 App (/MD, /openmp)\nStudio UI + HUD + WASAPI + Hotkeys + Injector"]
    Uninst["WinDictateUninstall.vcxproj\nWindows C++20 App (/MT Static CRT)\nUninstall.exe"]
    Setup["WinDictateSetup.vcxproj\nWindows C++20 App (/MT Static CRT)\nWinDictateSetupStub.exe"]
    Pack["Build-Installer.cmd\n--pack + XPRESS_HUFF -> WinDictate-Setup.exe"]

    Sln --> Whisper
    Sln --> App
    Sln --> Uninst
    Sln --> Setup
    Whisper --> App
    App --> Setup
    Uninst --> Setup
    Setup --> Pack
```

### Key Build Details

| Project | Output | CRT Linkage | Notable Compiler / Linker Configuration |
| :--- | :--- | :---: | :--- |
| **`whisper.vcxproj`** | `build\lib\<Cfg>\whisper.lib` | `/MD` | C++17 / C11, `/arch:AVX2`, `/openmp`, `GGML_AVX2`, `GGML_FMA`, `GGML_F16C`, `GGML_BMI2`, `GGML_USE_LLAMAFILE`, `GGML_USE_CPU_REPACK`. Uses `<ObjectFileName>$(IntDir)%(Filename)%(Extension).obj</ObjectFileName>` and explicit `x86_quants.c.obj` / `x86_repack.cpp.obj` overrides to avoid `.obj` filename collisions between `ggml.c`/`ggml.cpp` and generic vs x86 quantization files. |
| **`WinDictate.vcxproj`** | `build\bin\<Cfg>\WinDictate.exe` | `/MD` | C++20, `/W4`, `/SDL`, `/utf-8`, `/arch:AVX2` (Release), `/openmp`, custom Per-Monitor V2 DPI `app.manifest`. Links `whisper.lib`, `d2d1`, `dwrite`, `dwmapi`, `gdiplus`, `winhttp`, `winmm`, `ole32`, `shell32`, `comdlg32`. |
| **`WinDictateSetup.vcxproj`** | `build\bin\<Cfg>\WinDictateSetupStub.exe` | `/MT` | C++20 static CRT so `WinDictate-Setup.exe` launches on bare Windows machines prior to VC++ redistributable extraction. Links `Cabinet.lib`, `d2d1`, `dwrite`, `dwmapi`. |
| **`WinDictateUninstall.vcxproj`** | `build\bin\<Cfg>\Uninstall.exe` | `/MT` | C++20 static CRT so uninstallation succeeds even after VC++ runtime DLLs in the install folder are removed. |

---

## 3. End-to-End Runtime Pipeline

From microphone sound pressure to Unicode characters appearing at the user's cursor:

```mermaid
flowchart LR
    Mic["Microphone\n(WASAPI Shared)"] --> AC["AudioCapture Thread\n• Smart unmuted default\n• Phase-safe stereo downmix\n• 12-tap Hann sinc -> 16 kHz\n• 60 Hz high-pass filter"]
    AC -->|"16 kHz float32 chunks"| VAD["SpeechEngine::FeedAudio16k\n• 512-sample (32 ms) frames\n• Silero Neural VAD v6.2\n• 360 ms pre-roll ring buffer\n• Pause / 26 s segmentation"]
    VAD -->|"InferenceJob queue"| Worker["SpeechEngine::WorkerLoop\n• Quiet-mic peak norm (up to 14x)\n• CUDA GPU Plugin OR AVX2 CPU\n• Rolling 260-char prompt\n• Anti-hallucination & voice cmds"]
    Worker -->|"PostMessageW\nWM_APP_TRANSCRIPTION_READY"| UI["MainWindow UI Thread\n• Update History & HUD\n• Resolve tracked external HWND"]
    UI --> Inj["TextInjector\n• FocusExternalWindow\n• WaitForAndReleaseModifiers\n• Paced KEYEVENTF_UNICODE /\n  Clipboard Paste / WM_CHAR"]
    Inj --> Target["Active Cursor\n(Any Windows App)"]
```

---

## 4. Threading Model & Synchronization Architecture

WinDictate uses a strict **message-passing + dedicated-worker** concurrency architecture so the UI, global keyboard hook, and live WASAPI audio stream remain lock-free or microsecond-bounded even during heavy neural inference.

### Threads

| Thread | Owner | COM Model | Responsibility |
| :--- | :--- | :---: | :--- |
| **Main UI Thread** | `wWinMain` / `MainWindow` | `COINIT_APARTMENTTHREADED` | Win32 message pump, Direct2D Studio rendering, GDI+ 60 FPS `FloatingHud` timer (`1001`), 30 FPS Studio refresh & health timer (`2001`), `WH_KEYBOARD_LL` hook callback, `EVENT_SYSTEM_FOREGROUND` WinEvent callback, `TextInjector` execution. |
| **WASAPI Capture Thread** | `AudioCapture::m_thread` | `COINIT_MULTITHREADED` | Event-driven `WaitForMultipleObjects` (`{m_stopEvent, sampleReadyEvent}`), sample format decoding, phase-safe stereo mix, sinc resampling, 60 Hz HPF, RMS/waveform bar calculation, and calling `SpeechEngine::FeedAudio16k`. |
| **Inference Worker Thread** | `SpeechEngine::m_workerThread` | None | Sleeps on `m_queueCv`, dequeues `InferenceJob` items (dropping stale partial previews whenever a final commit job is queued behind them), executes Whisper inference, and posts results back to `MainWindow` via `PostMessageW`. |
| **Async Model Loader** | `MainWindow::LoadEngineAsync` | None (detached) | Initializes Whisper + Silero VAD contexts off the UI thread so the Studio window opens in <15 ms. Posts `WM_APP_ENGINE_STATUS` on completion. |
| **Model Download Worker** | `ModelManager::m_dlThread` | None | Streams `.bin` files over `WinHTTP` in 256 KB chunks into `<file>.part`, posts `WM_APP_MODEL_DL_PROGRESS` / `WM_APP_MODEL_DL_DONE`, and atomically renames via `MoveFileExW`. |
| **WAV Transcription Worker** | `MainWindow::PromptAndTranscribeWavFile` | None (detached) | Loads and resamples offline `.wav` files via `WavUtils::LoadWav16kMono` and runs `TranscribeBufferSync`. |

### Mutex Separation & Lock Hierarchy

A critical design choice in `SpeechEngine` is **decoupling Silero VAD from Whisper inference**:

- **`m_vadMutex`**: Guards only `m_vadCtx` (`whisper_vad_context*`), which runs in ~0.06–0.08 ms per 32 ms frame on 2 CPU threads. Because it is separate from `m_engineMutex`, live WASAPI audio ingestion and speech detection **never stall** while Whisper is running a 200 ms–5,000 ms inference job.
- **`m_engineMutex`**: Guards `m_ctx` (`whisper_context*`), `m_api`, `m_backendDesc`, and `m_rollingPromptContext`.
- **`m_streamMutex`**: Guards live utterance buffers (`m_preRollBuffer`, `m_vadFrameAccum`, `m_currentUtterance`, `m_uncommittedAudio`).
- **`m_queueMutex`**: Guards `m_jobQueue` and `m_stopWorker` (paired with `m_queueCv`). Always acquired **outside** `m_streamMutex` and `m_engineMutex` to guarantee deadlock freedom.
- **`m_resultMutex`**: Guards cross-thread handoff queues (`m_pendingResults`, `m_pendingPartial`, `m_pendingEngineStatus`) between worker threads and the UI thread.
- **`m_visMutex`**: Guards `AudioCapture::m_visualBars` (16 floats) and `m_activeDeviceName`.

### Custom Win32 Message Bus (`src/resource.h`)

All worker threads communicate with the UI thread exclusively via asynchronous `PostMessageW`:

| Message | Constant | Direction | Purpose |
| :--- | :--- | :--- | :--- |
| `WM_APP + 1` | `WM_APP_TRAY_CALLBACK` | Shell -> `MainWindow` | System tray left-click (restore) and right-click (context menu) |
| `WM_APP + 2` | `WM_APP_HOTKEY_EVENT` | `GlobalHotkey` -> `MainWindow` | `ToggleDictation`, `StartPushToTalk`, `StopPushToTalk`, `CancelDictation` |
| `WM_APP + 3` | `WM_APP_TRANSCRIPTION_READY` | `SpeechEngine` / WAV worker -> `MainWindow` | Final utterance or voice command ready (`wParam == 1` indicates WAV file) |
| `WM_APP + 4` | `WM_APP_PARTIAL_PREVIEW` | `SpeechEngine` -> `MainWindow` | Streaming partial text preview for HUD and Studio hero banner |
| `WM_APP + 5` | `WM_APP_ENGINE_STATUS` | Loader / WAV worker -> `MainWindow` | Model load completion or status/error banner update |
| `WM_APP + 6` | `WM_APP_MODEL_DL_PROGRESS` | `ModelManager` -> `MainWindow` | Percentage update (`0–100`) to repaint download progress bar |
| `WM_APP + 7` | `WM_APP_MODEL_DL_DONE` | `ModelManager` -> `MainWindow` | Download finished (`wParam == 1` auto-activates the new model) |
| `WM_APP + 9` | `WM_APP_HUD_ACTION` | `FloatingHud` -> `MainWindow` | Non-activating Stop (`■`), Cancel (`✕`), or drag-finished position save |
| `WM_APP + 10` | `WM_APP_SHOW_STUDIO` | Secondary instance -> Primary `MainWindow` | Single-instance mutex (`Local\WinDictateSingleInstanceMutex`) activation signal |

---

## 5. Subsystem Deep Dives

### 5.1 WASAPI Audio Capture & Diagnostics (`src/AudioCapture.{h,cpp}`, `src/WavUtils.{h,cpp}`)

1. **Windows 11 Microphone Privacy Detection**:
   - On Windows 10/11, disabling OS Microphone Privacy causes WASAPI `IAudioClient::Initialize` and `Start` to still return `S_OK` while silently delivering zero-filled buffers.
   - `AudioCapture::CheckWindowsMicrophonePrivacy()` inspects `CapabilityAccessManager\ConsentStore\microphone` and `...\NonPackaged` (both `HKLM` and `HKCU`).
   - Additionally, `IsReceivingZeroSignal()` acts as a runtime watchdog: after `≥ 14,400` samples (900 ms at 16 kHz), if the absolute peak across all captured audio remains `< 0.000005f`, WinDictate alerts the user in both the Studio banner and the Floating HUD.
2. **Smart Default Microphone Resolution (`ResolveSmartDefaultDevice`)**:
   - Queries `eConsole` -> `eMultimedia` -> `eCommunications`.
   - Checks `IAudioEndpointVolume::GetMute()` and scalar volume, and detects virtual/loopback endpoints (`Steam Streaming`, `Stereo Mix`, `VB-Audio`, `Cable Output`, etc.).
   - If the OS default device is muted, at `≤ 1%` volume, or virtual, WinDictate performs a two-pass search across `DEVICE_STATE_ACTIVE` capture endpoints to select an unmuted physical microphone automatically.
3. **Capture Format & DSP Chain**:
   - Initializes WASAPI Shared Mode with a **250 ms** ring buffer using the endpoint's native `GetMixFormat` (`AUDCLNT_STREAMFLAGS_EVENTCALLBACK`) for maximum driver reliability, falling back to `AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM` 16 kHz Mono Float32 if needed.
   - Decodes 32-bit IEEE Float, 16-bit PCM, 24-bit packed PCM, and 32-bit integer PCM.
   - **Phase-Cancellation-Proof Stereo Downmix**: Computes sum energy $E_{\text{sum}}$ and difference energy $E_{\text{diff}}$ alongside per-channel energy $(E_0, E_1)$. If $E_{\text{diff}} > 3 \cdot E_{\text{sum}}$ (common on dual-mic laptop arrays with inverted polarity $R = -L$), it downmixes via $\frac{1}{2}(L - R)$ instead of cancelling speech. If one channel is dead ($E_0 > 16 \cdot E_1$ or vice versa), it preserves the active channel at full amplitude.
   - **Anti-Aliased Resampling**: `WavUtils::ResampleMono` converts native rates (e.g., 48 kHz / 44.1 kHz) to 16 kHz using a 12-tap Hann-windowed sinc lowpass kernel.
   - **DC & Rumble Removal**: Applies a 1st-order **60 Hz high-pass filter** ($\alpha = \frac{RC}{RC + dt}$) to eliminate microphone DC bias and desk thumps before VAD and Whisper mel-spectrogram extraction.
   - **In-Memory Glass Chimes**: `WavUtils::PlayDictationChime` synthesizes 85 ms two-tone RIFF WAV chimes in RAM (`D5 → A5` ascending start, `G5 → D5` descending stop) and plays them asynchronously via `PlaySoundW(SND_MEMORY | SND_ASYNC)` with zero audio asset files.

---

### 5.2 Neural Speech Engine & Dual-Backend Dispatch (`src/SpeechEngine.{h,cpp}`)

#### Dynamic CUDA Plugin vs Static AVX2 CPU Table (`WhisperApiTable`)
`SpeechEngine` abstracts all Whisper C API calls behind an internal function-pointer dispatch table (`WhisperApiTable`):
- **CUDA Mode (`BackendPreference::AutoGpuPreferred`)**:
  1. Checks `cuda\whisper.dll`, `cuda\ggml.dll`, `cuda\ggml-cuda.dll`, and host OS `nvcuda.dll`.
  2. Temporarily sets `SetDllDirectoryW(cudaDir)` and loads `ggml-base.dll`, `ggml.dll`, and `whisper.dll` with `LOAD_WITH_ALTERED_SEARCH_PATH`.
  3. Invokes `ggml_backend_load_all_from_path(cudaDir)` and queries `ggml_backend_dev_by_type(GGML_BACKEND_DEVICE_TYPE_GPU)` to verify a live CUDA device and extract its friendly name (e.g., `NVIDIA GeForce RTX 3070 Laptop GPU`).
  4. Enables `cparams.use_gpu = true` and `cparams.flash_attn = true`.
- **Native CPU Fallback (`CreateNativeStatic`)**:
  - Binds directly to the statically linked `whisper.lib` compiled by `whisper.vcxproj` (AVX2 + FMA + F16C + BMI2 + Llamafile SGEMM + OpenMP), scaling thread count to approximate physical cores (`clamp(hardware_concurrency / 2, 4, 12)`).
  - For clips shorter than 14 seconds on CPU, dynamically shrinks `wparams.audio_ctx` (`clamp(((audioLen / 320) + 128 + 63) & ~63, 512, 1500)`), cutting encoder compute latency by up to ~2.5×.

#### Streaming Silero VAD State Machine

```mermaid
stateDiagram-v2
    [*] --> IdlePreRoll : BeginDictationSession()
    IdlePreRoll --> IdlePreRoll : Frame (32 ms) prob < 0.40\nKeep 360 ms ring buffer
    IdlePreRoll --> InSpeech : prob >= 0.40\nCopy pre-roll into utterance
    InSpeech --> InSpeech : prob >= 0.26\nReset silence timer;\nGPU partial preview every 1.4 s
    InSpeech --> PauseCount : prob < 0.26\nAccumulate silenceDurationMs
    PauseCount --> InSpeech : prob >= 0.26
    PauseCount --> CommitUtterance : silenceDurationMs >= pauseDurationMs\nOR utterance >= 26 s
    CommitUtterance --> IdlePreRoll : Enqueue Final InferenceJob\nClear utterance & fallback buffer
    InSpeech --> ManualCommit : EndDictationSession(true)\nPad 200 ms trailing silence
    IdlePreRoll --> ManualCommit : EndDictationSession(true)\nFallback uncommittedAudio peak > 0.0012
```

#### Post-Processing & Accuracy Safeguards
- **Quiet-Mic Peak Normalization**: If utterance peak falls in `(0.0015, 0.40)`, scales toward `0.68` (capped at `14×` gain) before mel conversion; pads clips under `1.05 s` (`16,800` samples) with clean trailing zeros for stable STFT framing.
- **Rolling Prompt Continuity**: Maintains the last 260 characters of committed utterances in `m_rollingPromptContext` and passes it via `wparams.initial_prompt` (with `no_context = true` to prevent Whisper decoder loops) so capitalization and terminology stay consistent across sentence pauses.
- **Anti-Hallucination & Voice Commands (`CleanAndFilterTranscript`)**:
  - Skips Whisper segments with `no_speech_prob > 0.82`.
  - Strips bracketed/parenthesized non-speech artifacts (`[BLANK_AUDIO]`, `[Music]`, `(typing)`, `*sigh*`).
  - Filters known Whisper silence hallucinations (`"thank you"`, `"thanks for watching"`, `"you"`, `"bye"`, etc.) when `avgNoSpeechProb > 0.52` or `durationSec < 0.55 s`.
  - Recognizes standalone and inline voice commands (`"scratch that"` / `"delete that"` / `"undo that"`, `"new line"` / `"next line"`, `"new paragraph"` / `"next paragraph"`).

---

### 5.3 Global Low-Level Keyboard Hook (`src/GlobalHotkey.{h,cpp}`)

`GlobalHotkey` installs a lightweight `WH_KEYBOARD_LL` hook on the UI thread:
- **Synthetic Event Immunity**: Immediately passes through any event with `LLKHF_INJECTED` set so keystrokes emitted by `TextInjector` never re-trigger hotkeys.
- **Double-Tap `Ctrl` (Left or Right)**: Tracks press duration (`≤ 300 ms`), inter-tap interval (`≤ 420 ms`), same-side key match, absence of intervening keys (preventing `Ctrl+C`/`Ctrl+V` false triggers), and absence of mouse clicks (preventing `Ctrl+Click` false triggers).
- **Hybrid `Ctrl + Shift + Space`**: Swallows `VK_SPACE` while chord is active. Pressing starts dictation immediately if idle (or stops if dictating); holding `≥ 700 ms` transitions into Push-to-Talk so releasing `Space` or `Ctrl` commits immediately, while tapping `< 700 ms` keeps hands-free continuous dictation active.
- **`Escape`**: Swallows `VK_ESCAPE` during active dictation and posts `CancelDictation`.

---

### 5.4 Cursor Target Tracking & Universal Text Injection (`src/MainWindow.cpp`, `src/TextInjector.{h,cpp}`)

1. **Active Editor Tracking**:
   - Registers an out-of-context WinEvent hook (`SetWinEventHook(EVENT_SYSTEM_FOREGROUND, ..., WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS)`) paired with 30 FPS polling.
   - `IsValidExternalTargetWindow()` ignores WinDictate's own PID (`m_hwnd`, `FloatingHud`) and Windows shell windows (`Shell_TrayWnd`, `Shell_SecondaryTrayWnd`, `NotifyIconOverflowWindow`, `TopLevelWindowForOverflowXamlIsland`, `Progman`, `WorkerW`, `TaskListThumbnailWnd`, `MultitaskingViewFrame`).
   - Consequently, even if the user clicks **`Start Dictation`** or **`Stop Dictating`** inside WinDictate Studio or the System Tray, WinDictate still knows the exact external application holding the user's cursor.
2. **Focus Restoration & Modifier Safety**:
   - `TextInjector::FocusExternalWindow()` uses temporary `AttachThreadInput` + `BringWindowToTop` + `SetForegroundWindow` + `SwitchToThisWindow` to restore foreground focus cleanly.
   - `WaitForAndReleaseModifiers(550)` waits for physical `Ctrl`/`Shift`/`Alt`/`Win` keys to be released (and synthesizes `KEYEVENTF_KEYUP` if still stuck) so injected text never accidentally triggers `Ctrl+S` / `Ctrl+W` shortcuts.
3. **Multi-Tier Injection**:
   - **Mode 0 — Direct Unicode (`SendUnicodeKeystrokes`)**: Sends `KEYEVENTF_UNICODE` events (keeping UTF-16 surrogate pairs atomic and mapping `\n` to hardware scan-coded `VK_RETURN`) in **2-character paced batches** (`1 ms` yield) so WinUI3 Notepad, Chromium, and Electron never drop rapid input bursts. Zero clipboard interference.
   - **Mode 1 — Clipboard Paste (`PasteViaClipboardWithRestore`)**: Snapshots existing `CF_UNICODETEXT`, places dictated text on the clipboard, sends discrete `VK_LCONTROL` down → `'V'` tap → `VK_LCONTROL` up with `8 ms` spacing, waits `140 ms` for the target app to complete `WM_PASTE`, and restores the previous clipboard contents.
   - **Fallback 1 (ForegroundLockTimeout)**: If Windows prevents foreground transfer, queries `GetGUIThreadInfo` (`hwndCaret` → `hwndFocus` → visible child) and posts `WM_CHAR` directly to the target text control.
   - **Fallback 2 (Elevated/Admin App UIPI)**: If `SendInput` returns `0` due to Windows User Interface Privilege Isolation (UIPI), WinDictate preserves the text on the clipboard and alerts the user to press `Ctrl+V`.
   - **Smart Continuation Spacing & Undo**: Tracks `m_hasInjectedInSession`, `m_lastEndedWithNewline`, and logical character count `m_lastBackspaceCount` so multi-sentence dictation automatically inserts spaces between utterances and `"scratch that"` sends exact `VK_BACK` keystrokes.

---

### 5.5 UI & Visual Rendering Layer (`src/MainWindow.{h,cpp}`, `src/FloatingHud.{h,cpp}`, `src/AppIconGenerator.{h,cpp}`)

- **WinDictate Studio (`MainWindow`)**:
  - Immediate-mode **Direct2D (`ID2D1HwndRenderTarget`) + DirectWrite** dark UI (`Segoe UI Variable Display` with `Segoe UI` fallback, ClearType antialiasing).
  - Windows 11 DWM integration via `DWMWA_USE_IMMERSIVE_DARK_MODE` (20) and `DWMWA_WINDOW_CORNER_PREFERENCE` (33 / `DWMWCP_ROUND`).
  - Full Per-Monitor V2 High-DPI awareness (`app.manifest` + `WM_DPICHANGED` live rescaling).
  - Three tabs (**Dictation & History**, **Models & GPU**, **Settings & Shortcuts**), dynamic microphone health alert card, live 16-bar audio meter, and persistent System Tray integration (`Shell_NotifyIconW` with `TaskbarCreated` Explorer-restart recovery).
- **Floating Microphone Pill (`FloatingHud`)**:
  - Topmost per-pixel alpha layered window (`WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE`) rendered at **60 FPS** into a 32-bit top-down ARGB DIB via GDI+ and composited with `UpdateLayeredWindow(..., ULW_ALPHA)`.
  - Returns `MA_NOACTIVATE` on `WM_MOUSEACTIVATE` so dragging the pill or clicking Stop (`■`) / Cancel (`✕`) never steals focus from the user's editor.
  - Dynamically positions at the bottom-center of whichever monitor hosts the active foreground window (or recalls the user's custom dragged coordinates).
- **Procedural Vector Icons (`AppIconGenerator`)**:
  - Generates crisp indigo/cyan (idle) and crimson/orange (recording) ARGB microphone `HICON` handles at runtime using GDI+ vector paths.

---

### 5.6 Settings Persistence & Deployment Path Resolution (`src/Settings.{h,cpp}`, `src/ModelManager.{h,cpp}`)

WinDictate supports three deployment layouts seamlessly via `SettingsManager`:

1. **Visual Studio Dev Layout** (`build\bin\Release\WinDictate.exe`): Walks up parent folders to locate `WinDictate.sln` / `models\ggml-silero-v6.2.0.bin`.
2. **User-Writable Installed / Portable Layout** (`%LOCALAPPDATA%\Programs\WinDictate\WinDictate.exe`): Stores `WinDictate.ini` and user-downloaded models directly alongside the executable.
3. **Read-Only System Install Layout** (`C:\Program Files\WinDictate\WinDictate.exe`): Uses a zero-trace write probe (`CreateFileW(..., FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE)`). When the install directory is read-only, `WinDictate.ini` and newly downloaded models automatically redirect to `%LOCALAPPDATA%\WinDictate`, while pre-bundled models are still read from `<InstallDir>\models`.

---

## 6. Native Self-Extracting Setup Installer & Uninstaller (`installer/`)

To keep the entire repository 100% native C++20 without third-party packaging dependencies (NSIS/Inno/WiX), `WinDictateSetupStub.exe` doubles as both the **archive packer (`--pack`)** and the **installer wizard / silent extractor**.

### Self-Extracting Executable Binary Layout

```text
+-----------------------------------------------------------------------+
|  PE Executable Stub (WinDictateSetupStub.exe, /MT static CRT, ~348 KB)|
+-----------------------------------------------------------------------+
|  Compressed Payload Stream (16 MB chunks via Windows Cabinet.lib      |
|  COMPRESS_ALGORITHM_XPRESS_HUFF; falls back to raw if incompressible) |
|    • ComponentGroup::CoreAndModels (0)                                |
|        WinDictate.exe, Uninstall.exe, README.md, samples\jfk.wav,     |
|        models\ggml-silero-v6.2.0.bin, models\ggml-large-v3-turbo-q5_0,|
|        msvcp140.dll, vcruntime140.dll, vcruntime140_1.dll,            |
|        concrt140.dll, vcomp140.dll                                    |
|    • ComponentGroup::CudaRuntime (1) — Optional Toggle                |
|        cuda\whisper.dll, cuda\ggml*.dll, cuda\cudart64_110.dll,       |
|        cuda\cublas64_11.dll, cuda\cublasLt64_11.dll                   |
+-----------------------------------------------------------------------+
|  Serialized File & Chunk Index Table (indexOffset .. +indexSize)      |
|    For each FileEntry:                                                |
|      pathChars (u32) | relativePath (UTF-16) | group (u32)            |
|      totalUncompressedSize (u64) | fnv1aHash (u64) | chunkCount (u32) |
|      ChunkRecord[]: archiveOffset(u64), rawSize(u32), storedSize(u32),|
|                     isCompressed(u8)                                  |
+-----------------------------------------------------------------------+
|  40-Byte ArchiveFooter (packed, EOF - 40 bytes)                       |
|    magicStart: 0x3150545344574E57 ("WNWDSTP1")                        |
|    indexOffset (u64) | indexSize (u64) | fileCount (u32) | rsv (u32)  |
|    magicEnd:   0x574E574453545031 ("1PTSDWNW")                        |
+-----------------------------------------------------------------------+
```

### Installation & Uninstallation Flow
- **Installer (`SetupMain.cpp`, `SetupArchive.cpp`)**:
  - Reads the 40-byte footer from `GetModuleFileNameW(nullptr)` to load the embedded file index.
  - Detects `nvcuda.dll` to pre-select GPU runtime extraction only on NVIDIA hardware.
  - Gracefully closes any running `WinDictate.exe` (`WM_COMMAND` `ID_TRAY_EXIT` → process termination fallback) before writing files.
  - Streams and decompresses each 16 MB chunk while computing a running **64-bit FNV-1a checksum**; aborts immediately on any mismatch.
  - Creates Start Menu & Desktop `.lnk` files via COM `IShellLinkW`, registers Windows **Installed Apps** (`HKCU\Software\Microsoft\Windows\CurrentVersion\Uninstall\WinDictate`), and optionally configures `HKCU\...\Run\WinDictate` (`"WinDictate.exe" --tray`).
- **Uninstaller (`Uninstall.cpp`)**:
  - Verifies `WinDictate.exe` exists in its directory as a safety guard, stops any running instance, removes shortcuts and registry keys, deletes all installed files/folders, and spawns a detached hidden `cmd.exe` command to self-delete `Uninstall.exe` and remove the empty installation directory after exit.
