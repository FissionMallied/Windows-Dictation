#include "SetupArchive.h"

#include <compressapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <algorithm>

#pragma comment(lib, "Cabinet.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

namespace fs = std::filesystem;

namespace wdsetup {

namespace {

constexpr uint64_t kFooterMagicStart = 0x3150545344574E57ULL; // "WNWDSTP1"
constexpr uint64_t kFooterMagicEnd   = 0x574E574453545031ULL;
constexpr uint32_t kChunkSize        = 16 * 1024 * 1024;      // 16 MB streaming blocks

#pragma pack(push, 1)
struct ArchiveFooter {
    uint64_t magicStart;
    uint64_t indexOffset;
    uint64_t indexSize;
    uint32_t fileCount;
    uint32_t reserved;
    uint64_t magicEnd;
};
#pragma pack(pop)

uint64_t UpdateFnv1a64(uint64_t hash, const uint8_t* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        hash ^= static_cast<uint64_t>(data[i]);
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool WriteExact(HANDLE hFile, const void* buf, DWORD len) {
    const uint8_t* p = static_cast<const uint8_t*>(buf);
    DWORD rem = len;
    while (rem > 0) {
        DWORD written = 0;
        if (!WriteFile(hFile, p, rem, &written, nullptr) || written == 0) {
            return false;
        }
        p += written;
        rem -= written;
    }
    return true;
}

bool ReadExact(HANDLE hFile, void* buf, DWORD len) {
    uint8_t* p = static_cast<uint8_t*>(buf);
    DWORD rem = len;
    while (rem > 0) {
        DWORD got = 0;
        if (!ReadFile(hFile, p, rem, &got, nullptr) || got == 0) {
            return false;
        }
        p += got;
        rem -= got;
    }
    return true;
}

uint64_t GetFilePos64(HANDLE hFile) {
    LARGE_INTEGER zero = {};
    LARGE_INTEGER pos = {};
    SetFilePointerEx(hFile, zero, &pos, FILE_CURRENT);
    return static_cast<uint64_t>(pos.QuadPart);
}

bool SeekAbs64(HANDLE hFile, uint64_t offset) {
    LARGE_INTEGER target = {};
    target.QuadPart = static_cast<LONGLONG>(offset);
    return SetFilePointerEx(hFile, target, nullptr, FILE_BEGIN) != FALSE;
}

std::string WideToUtf8Simple(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

void StopExistingWinDictateProcesses() {
    HWND hwnd = FindWindowW(L"WinDictateStudioWindowClass", nullptr);
    if (hwnd) {
        PostMessageW(hwnd, WM_COMMAND, 2005 /*ID_TRAY_EXIT*/, 0);
        for (int i = 0; i < 20; ++i) {
            if (!FindWindowW(L"WinDictateStudioWindowClass", nullptr)) break;
            Sleep(50);
        }
    }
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

bool CreateShellShortcut(const std::wstring& shortcutLnkPath,
                         const std::wstring& targetExePath,
                         const std::wstring& workingDir,
                         const std::wstring& description) {
    IShellLinkW* psl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IShellLinkW, reinterpret_cast<void**>(&psl));
    if (FAILED(hr) || !psl) return false;

    psl->SetPath(targetExePath.c_str());
    psl->SetWorkingDirectory(workingDir.c_str());
    psl->SetDescription(description.c_str());
    psl->SetIconLocation(targetExePath.c_str(), 0);

    IPersistFile* ppf = nullptr;
    hr = psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf));
    if (SUCCEEDED(hr) && ppf) {
        std::error_code ec;
        fs::create_directories(fs::path(shortcutLnkPath).parent_path(), ec);
        hr = ppf->Save(shortcutLnkPath.c_str(), TRUE);
        ppf->Release();
    }
    psl->Release();
    return SUCCEEDED(hr);
}

fs::path FindVcRedistDir() {
    fs::path vsRedistBase = L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\VC\\Redist\\MSVC";
    std::error_code ec;
    if (!fs::exists(vsRedistBase, ec)) {
        vsRedistBase = L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Professional\\VC\\Redist\\MSVC";
    }
    if (!fs::exists(vsRedistBase, ec)) {
        vsRedistBase = L"C:\\Program Files\\Microsoft Visual Studio\\2022\\Enterprise\\VC\\Redist\\MSVC";
    }
    if (fs::exists(vsRedistBase, ec)) {
        for (const auto& d : fs::directory_iterator(vsRedistBase, ec)) {
            if (d.is_directory() && fs::exists(d.path() / L"x64", ec)) {
                return d.path() / L"x64";
            }
        }
    }
    return {};
}

} // namespace

bool SetupEngine::DetectNvidiaGpu(std::wstring& outGpuHint) {
    HMODULE hNv = LoadLibraryW(L"nvcuda.dll");
    if (hNv) {
        FreeLibrary(hNv);
        outGpuHint = L"NVIDIA CUDA Driver Detected (GPU Acceleration Recommended)";
        return true;
    }
    outGpuHint = L"No NVIDIA CUDA Driver Detected (Native AVX2 CPU Engine Active)";
    return false;
}

std::wstring SetupEngine::GetDefaultInstallDir() {
    wchar_t localAppData[MAX_PATH * 2] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, static_cast<DWORD>(std::size(localAppData)));
    if (n > 0) {
        return (fs::path(localAppData) / L"Programs" / L"WinDictate").wstring();
    }
    return L"C:\\WinDictate";
}

bool SetupEngine::BuildSelfExtractingInstaller(const std::wstring& stubExePath,
                                               const std::wstring& projectRootDir,
                                               const std::wstring& outputSetupExePath,
                                               std::wstring& outLog) {
    std::wostringstream log;
    const fs::path root(projectRootDir);
    const fs::path releaseBin = root / L"build" / L"bin" / L"Release";

    struct SourceItem {
        fs::path srcPath;
        std::wstring relDest;
        ComponentGroup group;
    };
    std::vector<SourceItem> manifest;

    auto addRequired = [&](const fs::path& src, const std::wstring& rel, ComponentGroup grp) -> bool {
        std::error_code ec;
        if (!fs::exists(src, ec)) {
            log << L"ERROR: Missing required payload file: " << src.wstring() << L"\r\n";
            return false;
        }
        manifest.push_back({src, rel, grp});
        return true;
    };

    // 1. Core Application, Uninstaller, Documentation, Sample Audio & Offline Models
    if (!addRequired(releaseBin / L"WinDictate.exe", L"WinDictate.exe", ComponentGroup::CoreAndModels)) { outLog = log.str(); return false; }
    if (!addRequired(releaseBin / L"Uninstall.exe",  L"Uninstall.exe",  ComponentGroup::CoreAndModels)) { outLog = log.str(); return false; }
    if (!addRequired(root / L"README.md",            L"README.md",      ComponentGroup::CoreAndModels)) { outLog = log.str(); return false; }
    if (!addRequired(root / L"models" / L"ggml-silero-v6.2.0.bin",        L"models\\ggml-silero-v6.2.0.bin",        ComponentGroup::CoreAndModels)) { outLog = log.str(); return false; }
    if (!addRequired(root / L"models" / L"ggml-large-v3-turbo-q5_0.bin",  L"models\\ggml-large-v3-turbo-q5_0.bin",  ComponentGroup::CoreAndModels)) { outLog = log.str(); return false; }

    fs::path sampleJfk = root / L"third_party" / L"whisper.cpp" / L"samples" / L"jfk.wav";
    if (fs::exists(sampleJfk)) {
        manifest.push_back({sampleJfk, L"samples\\jfk.wav", ComponentGroup::CoreAndModels});
    }

    // 2. Official MSVC CRT + OpenMP Redistributable DLLs so clean Windows PCs run out-of-the-box
    const fs::path redistX64 = FindVcRedistDir();
    if (!redistX64.empty()) {
        std::error_code ec;
        for (const wchar_t* crtDll : {L"msvcp140.dll", L"vcruntime140.dll", L"vcruntime140_1.dll", L"concrt140.dll"}) {
            fs::path p = redistX64 / L"Microsoft.VC143.CRT" / crtDll;
            if (fs::exists(p, ec)) {
                manifest.push_back({p, crtDll, ComponentGroup::CoreAndModels});
            }
        }
        fs::path ompDll = redistX64 / L"Microsoft.VC143.OpenMP" / L"vcomp140.dll";
        if (fs::exists(ompDll, ec)) {
            manifest.push_back({ompDll, L"vcomp140.dll", ComponentGroup::CoreAndModels});
        }
    }

    // 3. NVIDIA CUDA GPU Acceleration Plugin Runtime (only essential runtime DLLs, skipping unused nvrtc/SDL2/llama)
    const fs::path cudaDir = root / L"cuda";
    std::error_code ec;
    if (fs::exists(cudaDir, ec)) {
        for (const auto& entry : fs::directory_iterator(cudaDir, ec)) {
            if (!entry.is_regular_file()) continue;
            std::wstring fname = entry.path().filename().wstring();
            std::wstring lower = fname;
            std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
            if (lower.size() < 4 || lower.substr(lower.size() - 4) != L".dll") continue;

            // Keep whisper.dll, ggml*.dll, cudart64_110.dll, cublas64_11.dll, cublasLt64_11.dll
            const bool needed =
                (lower == L"whisper.dll") ||
                (lower.rfind(L"ggml", 0) == 0) ||
                (lower == L"cudart64_110.dll") ||
                (lower == L"cublas64_11.dll") ||
                (lower == L"cublaslt64_11.dll");
            if (needed) {
                manifest.push_back({entry.path(), L"cuda\\" + fname, ComponentGroup::CudaRuntime});
            }
        }
    }

    // Prepare destination output directory and stream stub .exe directly into new output handle
    const fs::path outPath(outputSetupExePath);
    if (!outPath.parent_path().empty()) {
        fs::create_directories(outPath.parent_path(), ec);
    }
    const fs::path tmpOut = outPath.wstring() + L".tmp";
    fs::remove(tmpOut, ec);

    HANDLE hStub = CreateFileW(stubExePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hStub == INVALID_HANDLE_VALUE) {
        log << L"ERROR: Failed to open stub exe for reading (Win32 err=" << GetLastError() << L").\r\n";
        outLog = log.str();
        return false;
    }
    LARGE_INTEGER stubSize = {};
    if (!GetFileSizeEx(hStub, &stubSize) || stubSize.QuadPart <= 0 || stubSize.QuadPart > 64 * 1024 * 1024) {
        CloseHandle(hStub);
        log << L"ERROR: Invalid stub exe size.\r\n";
        outLog = log.str();
        return false;
    }
    std::vector<uint8_t> stubBytes(static_cast<size_t>(stubSize.QuadPart));
    if (!ReadExact(hStub, stubBytes.data(), static_cast<DWORD>(stubBytes.size()))) {
        CloseHandle(hStub);
        log << L"ERROR: Failed reading stub exe bytes.\r\n";
        outLog = log.str();
        return false;
    }
    CloseHandle(hStub);

    HANDLE hOut = CreateFileW(tmpOut.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hOut == INVALID_HANDLE_VALUE) {
        log << L"ERROR: Failed to create temporary output installer (Win32 err=" << GetLastError() << L").\r\n";
        outLog = log.str();
        return false;
    }

    if (!WriteExact(hOut, stubBytes.data(), static_cast<DWORD>(stubBytes.size()))) {
        CloseHandle(hOut);
        log << L"ERROR: Failed writing stub header to temporary installer.\r\n";
        outLog = log.str();
        return false;
    }

    COMPRESSOR_HANDLE hComp = nullptr;
    if (!CreateCompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &hComp)) {
        CloseHandle(hOut);
        log << L"ERROR: CreateCompressor(XPRESS_HUFF) failed.\r\n";
        outLog = log.str();
        return false;
    }

    std::vector<uint8_t> rawBuf(kChunkSize);
    std::vector<uint8_t> compBuf(kChunkSize + (kChunkSize / 16) + 65536);
    std::vector<FileEntry> entries;
    entries.reserve(manifest.size());

    uint64_t totalRawAll = 0;
    uint64_t totalStoredAll = 0;

    for (const auto& item : manifest) {
        HANDLE hIn = CreateFileW(item.srcPath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hIn == INVALID_HANDLE_VALUE) {
            CloseCompressor(hComp);
            CloseHandle(hOut);
            log << L"ERROR: Failed to read source file: " << item.srcPath.wstring() << L"\r\n";
            outLog = log.str();
            return false;
        }

        FileEntry fe;
        fe.relativePath = item.relDest;
        fe.group = item.group;
        fe.fnv1aHash = 14695981039346656037ULL;

        while (true) {
            DWORD bytesRead = 0;
            if (!ReadFile(hIn, rawBuf.data(), kChunkSize, &bytesRead, nullptr)) {
                CloseHandle(hIn);
                CloseCompressor(hComp);
                CloseHandle(hOut);
                log << L"ERROR: Read failure on " << item.srcPath.wstring() << L"\r\n";
                outLog = log.str();
                return false;
            }
            if (bytesRead == 0) break;

            fe.totalUncompressedSize += bytesRead;
            fe.fnv1aHash = UpdateFnv1a64(fe.fnv1aHash, rawBuf.data(), bytesRead);

            ChunkRecord cr;
            cr.archiveOffset = GetFilePos64(hOut);
            cr.uncompressedSize = bytesRead;

            SIZE_T compressedBytes = 0;
            if (Compress(hComp, rawBuf.data(), bytesRead, compBuf.data(), compBuf.size(), &compressedBytes) &&
                compressedBytes > 0 && compressedBytes < bytesRead) {
                cr.storedSize = static_cast<uint32_t>(compressedBytes);
                cr.isCompressed = 1;
                if (!WriteExact(hOut, compBuf.data(), cr.storedSize)) {
                    CloseHandle(hIn);
                    CloseCompressor(hComp);
                    CloseHandle(hOut);
                    outLog = L"ERROR: Disk write failed while writing compressed chunk.\r\n";
                    return false;
                }
            } else {
                cr.storedSize = bytesRead;
                cr.isCompressed = 0;
                if (!WriteExact(hOut, rawBuf.data(), cr.storedSize)) {
                    CloseHandle(hIn);
                    CloseCompressor(hComp);
                    CloseHandle(hOut);
                    outLog = L"ERROR: Disk write failed while writing raw chunk.\r\n";
                    return false;
                }
            }

            totalRawAll += cr.uncompressedSize;
            totalStoredAll += cr.storedSize;
            fe.chunks.push_back(cr);
        }

        CloseHandle(hIn);
        log << L"  Packed: " << std::left << std::setw(42) << fe.relativePath
            << L" (" << std::fixed << std::setprecision(2)
            << (static_cast<double>(fe.totalUncompressedSize) / (1024.0 * 1024.0)) << L" MB)\r\n";
        entries.push_back(std::move(fe));
    }

    CloseCompressor(hComp);

    // Serialize File & Chunk Index Table
    const uint64_t indexOffset = GetFilePos64(hOut);
    std::vector<uint8_t> indexBlob;
    indexBlob.reserve(64 * 1024);

    auto appendBytes = [&](const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        indexBlob.insert(indexBlob.end(), b, b + n);
    };
    auto appendU32 = [&](uint32_t v) { appendBytes(&v, sizeof(v)); };
    auto appendU64 = [&](uint64_t v) { appendBytes(&v, sizeof(v)); };

    for (const auto& fe : entries) {
        const uint32_t pathChars = static_cast<uint32_t>(fe.relativePath.size());
        appendU32(pathChars);
        appendBytes(fe.relativePath.data(), pathChars * sizeof(wchar_t));
        appendU32(static_cast<uint32_t>(fe.group));
        appendU64(fe.totalUncompressedSize);
        appendU64(fe.fnv1aHash);
        const uint32_t chunkCount = static_cast<uint32_t>(fe.chunks.size());
        appendU32(chunkCount);
        for (const auto& cr : fe.chunks) {
            appendU64(cr.archiveOffset);
            appendU32(cr.uncompressedSize);
            appendU32(cr.storedSize);
            appendBytes(&cr.isCompressed, 1);
        }
    }

    if (!WriteExact(hOut, indexBlob.data(), static_cast<DWORD>(indexBlob.size()))) {
        CloseHandle(hOut);
        outLog = L"ERROR: Failed writing installer index table.\r\n";
        return false;
    }

    ArchiveFooter footer = {};
    footer.magicStart = kFooterMagicStart;
    footer.indexOffset = indexOffset;
    footer.indexSize = indexBlob.size();
    footer.fileCount = static_cast<uint32_t>(entries.size());
    footer.magicEnd = kFooterMagicEnd;

    if (!WriteExact(hOut, &footer, sizeof(footer))) {
        CloseHandle(hOut);
        outLog = L"ERROR: Failed writing installer footer.\r\n";
        return false;
    }

    const uint64_t finalExeBytes = GetFilePos64(hOut);
    FlushFileBuffers(hOut);
    CloseHandle(hOut);

    bool moved = false;
    DWORD moveErr = 0;
    for (int retry = 0; retry < 25; ++retry) {
        if (MoveFileExW(tmpOut.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        moveErr = GetLastError();
        Sleep(150);
    }
    if (!moved) {
        log << L"ERROR: Failed finalizing output installer file (Win32 err=" << moveErr << L").\r\n";
        outLog = log.str();
        return false;
    }

    log << L"------------------------------------------------------------\r\n"
        << L" Packed " << entries.size() << L" files ("
        << std::fixed << std::setprecision(1) << (static_cast<double>(totalRawAll) / (1024.0 * 1024.0))
        << L" MB raw -> " << (static_cast<double>(finalExeBytes) / (1024.0 * 1024.0))
        << L" MB self-extracting installer)\r\n"
        << L" Output: " << outPath.wstring() << L"\r\n";
    outLog = log.str();
    return true;
}

bool SetupEngine::ReadEmbeddedArchiveMetadata(const std::wstring& setupExePath,
                                              ArchiveMetadata& outMeta,
                                              std::wstring* outError) {
    outMeta = {};
    HANDLE hFile = CreateFileW(setupExePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        if (outError) *outError = L"Cannot open setup executable for reading.";
        return false;
    }

    LARGE_INTEGER fileSize = {};
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < static_cast<LONGLONG>(sizeof(ArchiveFooter) + 4096)) {
        CloseHandle(hFile);
        if (outError) *outError = L"This executable does not contain an embedded setup payload.";
        return false;
    }

    if (!SeekAbs64(hFile, static_cast<uint64_t>(fileSize.QuadPart) - sizeof(ArchiveFooter))) {
        CloseHandle(hFile);
        return false;
    }

    ArchiveFooter footer = {};
    if (!ReadExact(hFile, &footer, sizeof(footer)) ||
        footer.magicStart != kFooterMagicStart ||
        footer.magicEnd != kFooterMagicEnd ||
        footer.indexSize == 0 ||
        footer.indexSize > 64 * 1024 * 1024) {
        CloseHandle(hFile);
        if (outError) *outError = L"Setup payload footer signature not found.";
        return false;
    }

    if (!SeekAbs64(hFile, footer.indexOffset)) {
        CloseHandle(hFile);
        return false;
    }

    std::vector<uint8_t> blob(static_cast<size_t>(footer.indexSize));
    if (!ReadExact(hFile, blob.data(), static_cast<DWORD>(blob.size()))) {
        CloseHandle(hFile);
        if (outError) *outError = L"Failed reading setup file table.";
        return false;
    }
    CloseHandle(hFile);

    size_t pos = 0;
    auto readBytes = [&](void* dst, size_t n) -> bool {
        if (pos + n > blob.size()) return false;
        memcpy(dst, blob.data() + pos, n);
        pos += n;
        return true;
    };

    outMeta.files.reserve(footer.fileCount);
    for (uint32_t i = 0; i < footer.fileCount; ++i) {
        uint32_t pathChars = 0;
        if (!readBytes(&pathChars, sizeof(pathChars)) || pathChars == 0 || pathChars > 1024) return false;

        FileEntry fe;
        fe.relativePath.resize(pathChars);
        if (!readBytes(fe.relativePath.data(), pathChars * sizeof(wchar_t))) return false;

        uint32_t grp = 0;
        uint32_t chunkCount = 0;
        if (!readBytes(&grp, sizeof(grp))) return false;
        fe.group = static_cast<ComponentGroup>(grp);
        if (!readBytes(&fe.totalUncompressedSize, sizeof(fe.totalUncompressedSize))) return false;
        if (!readBytes(&fe.fnv1aHash, sizeof(fe.fnv1aHash))) return false;
        if (!readBytes(&chunkCount, sizeof(chunkCount)) || chunkCount > 100000) return false;

        fe.chunks.resize(chunkCount);
        for (uint32_t c = 0; c < chunkCount; ++c) {
            if (!readBytes(&fe.chunks[c].archiveOffset, sizeof(uint64_t))) return false;
            if (!readBytes(&fe.chunks[c].uncompressedSize, sizeof(uint32_t))) return false;
            if (!readBytes(&fe.chunks[c].storedSize, sizeof(uint32_t))) return false;
            if (!readBytes(&fe.chunks[c].isCompressed, 1)) return false;
        }

        if (fe.group == ComponentGroup::CudaRuntime) {
            outMeta.cudaBytes += fe.totalUncompressedSize;
        } else {
            outMeta.coreBytes += fe.totalUncompressedSize;
        }
        outMeta.files.push_back(std::move(fe));
    }

    return true;
}

bool SetupEngine::PerformInstallation(const std::wstring& setupExePath,
                                      const ArchiveMetadata& meta,
                                      const InstallOptions& opts,
                                      ProgressCallback onProgress,
                                      std::wstring& outError) {
    if (opts.targetDir.empty()) {
        outError = L"Installation directory cannot be empty.";
        return false;
    }

    if (onProgress) onProgress(1, L"Preparing target directory & stopping running instances…");
    StopExistingWinDictateProcesses();

    const fs::path targetRoot(opts.targetDir);
    std::error_code ec;
    fs::create_directories(targetRoot, ec);
    if (!fs::exists(targetRoot, ec)) {
        outError = L"Unable to create target folder (check permissions): " + opts.targetDir;
        return false;
    }

    HANDLE hArchive = CreateFileW(setupExePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (hArchive == INVALID_HANDLE_VALUE) {
        outError = L"Failed to open installer archive for extraction.";
        return false;
    }

    DECOMPRESSOR_HANDLE hDecomp = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_XPRESS_HUFF, nullptr, &hDecomp)) {
        CloseHandle(hArchive);
        outError = L"Failed to initialize Windows XPRESS_HUFF decompressor.";
        return false;
    }

    const uint64_t totalToExtract = meta.coreBytes + (opts.includeCudaRuntime ? meta.cudaBytes : 0ULL);
    uint64_t extractedSoFar = 0;

    std::vector<uint8_t> compBuf(kChunkSize + (kChunkSize / 16) + 65536);
    std::vector<uint8_t> rawBuf(kChunkSize);

    for (const auto& fe : meta.files) {
        if (fe.group == ComponentGroup::CudaRuntime && !opts.includeCudaRuntime) {
            continue;
        }

        const fs::path dstFile = targetRoot / fe.relativePath;
        fs::create_directories(dstFile.parent_path(), ec);

        HANDLE hOut = CreateFileW(dstFile.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hOut == INVALID_HANDLE_VALUE) {
            CloseDecompressor(hDecomp);
            CloseHandle(hArchive);
            outError = L"Cannot write file (check permissions or locked file): " + dstFile.wstring();
            return false;
        }

        uint64_t verifyHash = 14695981039346656037ULL;
        const std::wstring shortName = fs::path(fe.relativePath).filename().wstring();

        for (const auto& cr : fe.chunks) {
            if (!SeekAbs64(hArchive, cr.archiveOffset)) {
                CloseHandle(hOut);
                CloseDecompressor(hDecomp);
                CloseHandle(hArchive);
                outError = L"Archive seek error while extracting " + shortName;
                return false;
            }

            if (cr.uncompressedSize > rawBuf.size()) rawBuf.resize(cr.uncompressedSize);
            if (cr.storedSize > compBuf.size()) compBuf.resize(cr.storedSize);

            if (cr.isCompressed) {
                if (!ReadExact(hArchive, compBuf.data(), cr.storedSize)) {
                    CloseHandle(hOut);
                    CloseDecompressor(hDecomp);
                    CloseHandle(hArchive);
                    outError = L"Archive read error while extracting " + shortName;
                    return false;
                }
                SIZE_T decompBytes = 0;
                if (!Decompress(hDecomp, compBuf.data(), cr.storedSize,
                                rawBuf.data(), cr.uncompressedSize, &decompBytes) ||
                    decompBytes != cr.uncompressedSize) {
                    CloseHandle(hOut);
                    CloseDecompressor(hDecomp);
                    CloseHandle(hArchive);
                    outError = L"Decompression failed on " + shortName;
                    return false;
                }
            } else {
                if (!ReadExact(hArchive, rawBuf.data(), cr.uncompressedSize)) {
                    CloseHandle(hOut);
                    CloseDecompressor(hDecomp);
                    CloseHandle(hArchive);
                    outError = L"Archive read error on " + shortName;
                    return false;
                }
            }

            verifyHash = UpdateFnv1a64(verifyHash, rawBuf.data(), cr.uncompressedSize);

            if (!WriteExact(hOut, rawBuf.data(), cr.uncompressedSize)) {
                CloseHandle(hOut);
                CloseDecompressor(hDecomp);
                CloseHandle(hArchive);
                outError = L"Disk full or write failure on " + shortName;
                return false;
            }

            extractedSoFar += cr.uncompressedSize;
            if (onProgress && totalToExtract > 0) {
                int pct = std::clamp(2 + static_cast<int>((extractedSoFar * 92ULL) / totalToExtract), 2, 94);
                onProgress(pct, L"Extracting " + fe.relativePath + L"…");
            }
        }

        CloseHandle(hOut);

        if (verifyHash != fe.fnv1aHash) {
            CloseDecompressor(hDecomp);
            CloseHandle(hArchive);
            outError = L"Integrity checksum mismatch on " + fe.relativePath;
            return false;
        }
    }

    CloseDecompressor(hDecomp);
    CloseHandle(hArchive);

    // Create Desktop & Start Menu Shortcuts
    const std::wstring mainExe = (targetRoot / L"WinDictate.exe").wstring();
    const std::wstring uninstExe = (targetRoot / L"Uninstall.exe").wstring();

    if (opts.createShortcuts) {
        if (onProgress) onProgress(96, L"Creating Desktop and Start Menu shortcuts…");

        PWSTR pszDesktop = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &pszDesktop)) && pszDesktop) {
            fs::path lnk = fs::path(pszDesktop) / L"WinDictate.lnk";
            CoTaskMemFree(pszDesktop);
            CreateShellShortcut(lnk.wstring(), mainExe, targetRoot.wstring(),
                                L"WinDictate — Offline Neural Speech-to-Text Dictation");
        }

        PWSTR pszPrograms = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &pszPrograms)) && pszPrograms) {
            fs::path menuDir = fs::path(pszPrograms) / L"WinDictate";
            CoTaskMemFree(pszPrograms);
            CreateShellShortcut((menuDir / L"WinDictate.lnk").wstring(), mainExe, targetRoot.wstring(),
                                L"WinDictate — Offline Neural Speech-to-Text Dictation");
            CreateShellShortcut((menuDir / L"Uninstall WinDictate.lnk").wstring(), uninstExe, targetRoot.wstring(),
                                L"Uninstall WinDictate");
        }
    }

    // Register Windows Installed Apps (Add/Remove Programs) + Windows Startup
    if (opts.registerWithWindows) {
        if (onProgress) onProgress(98, L"Registering application with Windows…");

        HKEY hUninst = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
                            L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WinDictate",
                            0, nullptr, 0, KEY_WRITE, nullptr, &hUninst, nullptr) == ERROR_SUCCESS) {
            auto setSz = [&](const wchar_t* name, const std::wstring& val) {
                RegSetValueExW(hUninst, name, 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(val.c_str()),
                               static_cast<DWORD>((val.size() + 1) * sizeof(wchar_t)));
            };
            auto setDword = [&](const wchar_t* name, DWORD val) {
                RegSetValueExW(hUninst, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
            };

            const std::wstring uninstCmd = L"\"" + uninstExe + L"\"";
            setSz(L"DisplayName", L"WinDictate — Offline Neural Dictation");
            setSz(L"DisplayVersion", L"1.0.0");
            setSz(L"Publisher", L"WinDictate Open Source");
            setSz(L"DisplayIcon", mainExe);
            setSz(L"InstallLocation", targetRoot.wstring());
            setSz(L"UninstallString", uninstCmd);
            setDword(L"EstimatedSize", static_cast<DWORD>(totalToExtract / 1024ULL)); // Size in KB
            setDword(L"NoModify", 1);
            setDword(L"NoRepair", 1);
            RegCloseKey(hUninst);
        }

        HKEY hRun = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                          0, KEY_SET_VALUE, &hRun) == ERROR_SUCCESS) {
            if (opts.runAtStartup) {
                std::wstring startupCmd = L"\"" + mainExe + L"\" --tray";
                RegSetValueExW(hRun, L"WinDictate", 0, REG_SZ,
                               reinterpret_cast<const BYTE*>(startupCmd.c_str()),
                               static_cast<DWORD>((startupCmd.size() + 1) * sizeof(wchar_t)));
            } else {
                RegDeleteValueW(hRun, L"WinDictate");
            }
            RegCloseKey(hRun);
        }
    }

    if (onProgress) onProgress(100, L"Installation complete!");
    return true;
}

} // namespace wdsetup
