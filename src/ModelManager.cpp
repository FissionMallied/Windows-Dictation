#include "ModelManager.h"
#include "Settings.h"
#include "resource.h"

#include <winhttp.h>
#include <filesystem>
#include <fstream>

#pragma comment(lib, "winhttp.lib")

namespace fs = std::filesystem;

namespace wd {

ModelManager::ModelManager() = default;

ModelManager::~ModelManager() {
    CancelDownload();
}

const std::vector<ModelSpec>& ModelManager::GetCatalog() {
    static const std::vector<ModelSpec> catalog = {
        {
            "large-v3-turbo-q5_0",
            L"Whisper Large-v3-Turbo (Q5_0)  ★ Default",
            L"MacBook-grade accuracy, punctuation & capitalization • 99 Languages + English • ~120ms on RTX GPU",
            L"574 MB",
            L"ggml-large-v3-turbo-q5_0.bin",
            L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-turbo-q5_0.bin",
            true
        },
        {
            "large-v3-turbo-q8_0",
            L"Whisper Large-v3-Turbo (Q8_0)",
            L"Maximum 8-bit precision Large-v3-Turbo • 99 Languages + English • Studio transcription tier",
            L"874 MB",
            L"ggml-large-v3-turbo-q8_0.bin",
            L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-large-v3-turbo-q8_0.bin",
            true
        },
        {
            "small.en-q5_1",
            L"Whisper Small.en (Q5_1)",
            L"Fast, crisp English-only model • Great balance for CPU-only battery operation",
            L"190 MB",
            L"ggml-small.en-q5_1.bin",
            L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-small.en-q5_1.bin",
            false
        },
        {
            "base.en",
            L"Whisper Base.en (F16)",
            L"Ultra-lightweight instant English-only model • Lowest RAM & CPU usage",
            L"148 MB",
            L"ggml-base.en.bin",
            L"https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en.bin",
            false
        }
    };
    return catalog;
}

std::wstring ModelManager::GetModelFilePath(const std::string& modelId) {
    std::wstring fname = SettingsManager::Utf8ToWide("ggml-" + modelId + ".bin");
    for (const auto& m : GetCatalog()) {
        if (m.id == modelId) {
            fname = m.fileName;
            break;
        }
    }
    std::error_code ec;
    fs::path bundled = fs::path(SettingsManager::GetBundledModelsDir()) / fname;
    if (fs::exists(bundled, ec) && fs::file_size(bundled, ec) > (1024 * 1024)) {
        return bundled.wstring();
    }
    return (fs::path(SettingsManager::GetModelsDir()) / fname).wstring();
}

std::wstring ModelManager::GetVadModelFilePath() {
    std::error_code ec;
    fs::path bundled = fs::path(SettingsManager::GetBundledModelsDir()) / L"ggml-silero-v6.2.0.bin";
    if (fs::exists(bundled, ec) && fs::file_size(bundled, ec) > 10240) {
        return bundled.wstring();
    }
    return (fs::path(SettingsManager::GetModelsDir()) / L"ggml-silero-v6.2.0.bin").wstring();
}

bool ModelManager::IsModelDownloaded(const std::string& modelId) {
    std::error_code ec;
    fs::path p(GetModelFilePath(modelId));
    return fs::exists(p, ec) && fs::file_size(p, ec) > (1024 * 1024);
}

std::string ModelManager::GetDownloadingModelId() const {
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_downloadingId;
}

bool ModelManager::StartDownloadAsync(const std::string& modelId, HWND notifyHwnd) {
    if (m_downloading.load()) return false;

    const ModelSpec* found = nullptr;
    for (const auto& m : GetCatalog()) {
        if (m.id == modelId) {
            found = &m;
            break;
        }
    }
    if (!found) return false;

    if (m_dlThread.joinable()) {
        m_dlThread.join();
    }

    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_downloadingId = modelId;
    }
    m_cancelFlag.store(false);
    m_progressPct.store(0);
    m_downloading.store(true);

    m_dlThread = std::thread(&ModelManager::DownloadWorker, this, *found, notifyHwnd);
    return true;
}

void ModelManager::CancelDownload() {
    m_cancelFlag.store(true);
    if (m_dlThread.joinable()) {
        m_dlThread.join();
    }
    m_downloading.store(false);
}

void ModelManager::DownloadWorker(ModelSpec spec, HWND notifyHwnd) {
    const std::wstring finalPath = GetModelFilePath(spec.id);
    const std::wstring partPath = finalPath + L".part";

    // Also ensure Silero VAD exists if missing
    const std::wstring vadPath = GetVadModelFilePath();
    if (!fs::exists(vadPath)) {
        std::wstring dummyErr;
        std::atomic<int> dummyPct{0};
        DownloadFileWinHttp(
            L"https://huggingface.co/ggml-org/whisper-vad/resolve/main/ggml-silero-v6.2.0.bin",
            vadPath, m_cancelFlag, dummyPct, nullptr, dummyErr);
    }

    std::wstring err;
    bool ok = DownloadFileWinHttp(spec.downloadUrl, partPath, m_cancelFlag, m_progressPct, notifyHwnd, err);
    if (ok && !m_cancelFlag.load()) {
        ok = (MoveFileExW(partPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0);
    } else {
        std::error_code ec;
        fs::remove(partPath, ec);
    }

    m_downloading.store(false);
    if (notifyHwnd) {
        PostMessageW(notifyHwnd, WM_APP_MODEL_DL_DONE, ok ? 1 : 0, 0);
    }
}

bool ModelManager::DownloadFileWinHttp(const std::wstring& url,
                                       const std::wstring& destPath,
                                       std::atomic<bool>& cancelFlag,
                                       std::atomic<int>& progressPct,
                                       HWND notifyHwnd,
                                       std::wstring& outErr) {
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t hostName[256] = {};
    wchar_t urlPath[2048] = {};
    uc.lpszHostName = hostName;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(hostName));
    uc.lpszUrlPath = urlPath;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(urlPath));

    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
        outErr = L"Invalid model download URL.";
        return false;
    }

    HINTERNET hSession = WinHttpOpen(L"WinDictate/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) {
        outErr = L"WinHttpOpen failed.";
        return false;
    }

    // Enable automatic HTTP/HTTPS redirects (HuggingFace CDN 302 redirects)
    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy));

    HINTERNET hConnect = WinHttpConnect(hSession, hostName, uc.nPort, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        outErr = L"Failed to connect to HuggingFace host.";
        return false;
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", urlPath, nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hRequest) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        outErr = L"Failed to open HTTPS request.";
        return false;
    }

    bool success = false;
    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {

        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);

        if (statusCode == 200) {
            wchar_t clBuf[64] = {};
            DWORD clSize = sizeof(clBuf);
            uint64_t totalBytes = 0;
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH,
                                    WINHTTP_HEADER_NAME_BY_INDEX, clBuf, &clSize, WINHTTP_NO_HEADER_INDEX)) {
                totalBytes = _wtoi64(clBuf);
            }

            std::ofstream out(fs::path(destPath), std::ios::binary | std::ios::trunc);
            if (out.is_open()) {
                std::vector<char> buffer(256 * 1024);
                uint64_t downloaded = 0;
                int lastReportedPct = -1;
                bool ioOk = true;

                while (!cancelFlag.load()) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
                        ioOk = false;
                        break;
                    }
                    if (avail == 0) break; // EOF

                    const DWORD toRead = (avail > buffer.size()) ? static_cast<DWORD>(buffer.size()) : avail;
                    DWORD bytesRead = 0;
                    if (!WinHttpReadData(hRequest, buffer.data(), toRead, &bytesRead)) {
                        ioOk = false;
                        break;
                    }
                    if (bytesRead == 0) break;

                    out.write(buffer.data(), bytesRead);
                    if (!out.good()) {
                        ioOk = false;
                        break;
                    }

                    downloaded += bytesRead;
                    if (totalBytes > 0) {
                        int pct = static_cast<int>((downloaded * 100ULL) / totalBytes);
                        if (pct != lastReportedPct) {
                            lastReportedPct = pct;
                            progressPct.store(pct);
                            if (notifyHwnd) {
                                PostMessageW(notifyHwnd, WM_APP_MODEL_DL_PROGRESS, static_cast<WPARAM>(pct), 0);
                            }
                        }
                    }
                }
                out.close();
                success = ioOk && !cancelFlag.load() && downloaded > 1024;
            }
        } else {
            outErr = L"HTTP status " + std::to_wstring(statusCode);
        }
    } else {
        outErr = L"Network error while downloading model.";
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return success;
}

} // namespace wd
