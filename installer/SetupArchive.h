#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <cstdint>
#include <functional>

namespace wdsetup {

enum class ComponentGroup : uint32_t {
    CoreAndModels = 0, // WinDictate.exe, Uninstall.exe, VC++ CRT/OpenMP, Whisper Large-v3-Turbo + Silero VAD
    CudaRuntime   = 1  // NVIDIA CUDA 11.8 + cuBLAS + ggml-cuda GPU acceleration plugin
};

struct ChunkRecord {
    uint64_t archiveOffset = 0;
    uint32_t uncompressedSize = 0;
    uint32_t storedSize = 0;
    uint8_t  isCompressed = 0;
};

struct FileEntry {
    std::wstring relativePath; // e.g. L"WinDictate.exe", L"models\\ggml-large-v3-turbo-q5_0.bin"
    ComponentGroup group = ComponentGroup::CoreAndModels;
    uint64_t totalUncompressedSize = 0;
    uint64_t fnv1aHash = 0;
    std::vector<ChunkRecord> chunks;
};

struct ArchiveMetadata {
    std::vector<FileEntry> files;
    uint64_t coreBytes = 0;
    uint64_t cudaBytes = 0;
};

struct InstallOptions {
    std::wstring targetDir;
    bool includeCudaRuntime = true;
    bool createShortcuts = true;
    bool runAtStartup = false;
    bool registerWithWindows = true;
    bool launchAfterInstall = true;
};

using ProgressCallback = std::function<void(int percent, const std::wstring& statusText)>;

class SetupEngine {
public:
    // Packs the compiled Release distribution + models + CUDA DLLs into a single self-extracting Setup .exe
    static bool BuildSelfExtractingInstaller(const std::wstring& stubExePath,
                                             const std::wstring& projectRootDir,
                                             const std::wstring& outputSetupExePath,
                                             std::wstring& outLog);

    // Reads the embedded payload manifest from the end of the running Setup .exe
    static bool ReadEmbeddedArchiveMetadata(const std::wstring& setupExePath,
                                            ArchiveMetadata& outMeta,
                                            std::wstring* outError = nullptr);

    // Extracts selected components, creates shortcuts, and registers Windows Installed Apps & Startup entries
    static bool PerformInstallation(const std::wstring& setupExePath,
                                    const ArchiveMetadata& meta,
                                    const InstallOptions& opts,
                                    ProgressCallback onProgress,
                                    std::wstring& outError);

    static bool DetectNvidiaGpu(std::wstring& outGpuHint);
    static std::wstring GetDefaultInstallDir();
};

} // namespace wdsetup
