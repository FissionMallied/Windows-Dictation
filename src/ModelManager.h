#pragma once

#include <windows.h>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <mutex>

namespace wd {

struct ModelSpec {
    std::string id;           // e.g. "large-v3-turbo-q5_0"
    std::wstring title;       // e.g. "Whisper Large-v3-Turbo (Q5_0)"
    std::wstring subtitle;    // Accuracy / speed / language notes
    std::wstring sizeLabel;   // e.g. "574 MB"
    std::wstring fileName;    // e.g. "ggml-large-v3-turbo-q5_0.bin"
    std::wstring downloadUrl; // HuggingFace HTTPS URL
    bool multilingual = true;
};

class ModelManager {
public:
    ModelManager();
    ~ModelManager();

    static const std::vector<ModelSpec>& GetCatalog();
    static std::wstring GetModelFilePath(const std::string& modelId);
    static std::wstring GetVadModelFilePath();
    static bool IsModelDownloaded(const std::string& modelId);

    bool IsDownloading() const { return m_downloading.load(); }
    std::string GetDownloadingModelId() const;
    int GetDownloadProgressPercent() const { return m_progressPct.load(); }

    // Downloads model asynchronously via native Windows WinHTTP and posts WM_APP_MODEL_DL_PROGRESS / WM_APP_MODEL_DL_DONE.
    bool StartDownloadAsync(const std::string& modelId, HWND notifyHwnd);
    void CancelDownload();

private:
    void DownloadWorker(ModelSpec spec, HWND notifyHwnd);
    static bool DownloadFileWinHttp(const std::wstring& url,
                                    const std::wstring& destPath,
                                    std::atomic<bool>& cancelFlag,
                                    std::atomic<int>& progressPct,
                                    HWND notifyHwnd,
                                    std::wstring& outErr);

    std::atomic<bool> m_downloading{false};
    std::atomic<bool> m_cancelFlag{false};
    std::atomic<int> m_progressPct{0};
    mutable std::mutex m_mutex;
    std::string m_downloadingId;
    std::thread m_dlThread;
};

} // namespace wd
