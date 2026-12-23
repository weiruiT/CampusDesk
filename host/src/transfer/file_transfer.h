#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class FileTransferManager {
public:
    struct Callbacks {
        std::function<bool(const std::string& jsonText)> sendText;
        std::function<bool(const uint8_t* data, size_t size)> sendBinary;
        std::function<size_t()> bufferedAmount;
        // Called on upload completion: (savedUtf8Name, sizeBytes, displayDirUtf8)
        std::function<void(const std::string& name, uint64_t size, const std::string& dir)> onFileReceived;
        // Called when a complete clipboard PNG/image arrives over file-transfer DC.
        // Returns true on success and populates outWidth/outHeight; false populates error.
        std::function<bool(const uint8_t* data, size_t size, int* outWidth, int* outHeight,
                           std::string* error)> onClipboardImage;
    };

    static constexpr uint64_t kDefaultMaxFileBytes = 500ull * 1024ull * 1024ull; // 500 MiB
    static constexpr uint64_t kMaxClipImageBytes = 25ull * 1024ull * 1024ull; // 25 MiB
    static constexpr size_t kChunkSize = 16384; // 16 KiB safe SCTP chunk size

    // Returns default transfer directory: %USERPROFILE%\Downloads\CampusDesk (using SHGetKnownFolderPath FOLDERID_Downloads).
    static std::filesystem::path defaultTransferDir();

    // Sanitizes a user-supplied filename to a safe basename (no /, \, :, .., control chars, or Windows reserved names).
    // Returns empty string if filename cannot be safely sanitized.
    static std::string sanitizeFilename(const std::string& rawName);

    // Self-test helper: tests sanitizeFilename (traversal/reserved names) and unique filename dedup in a temp dir.
    static bool runSelfTest(std::string* error = nullptr);

    FileTransferManager(std::filesystem::path transferDir, uint64_t maxFileBytes, Callbacks callbacks);
    ~FileTransferManager();
    FileTransferManager(const FileTransferManager&) = delete;
    FileTransferManager& operator=(const FileTransferManager&) = delete;

    const std::filesystem::path& transferDir() const { return m_transferDir; }
    std::string displayDirUtf8() const;

    // Called from WebRTC DataChannel callbacks (thread-safe).
    void handleTextMessage(const std::string& text);
    void handleBinaryMessage(const uint8_t* data, size_t size);
    void handleChannelClosed();

    // Stops any active upload/download and cleans up partial files.
    void shutdown();

private:
    static bool resolveUniqueFinalPath(const std::filesystem::path& dir,
                                       const std::string& safeName,
                                       std::string* outFinalName,
                                       std::filesystem::path* outFinalPath);

    void handleListMessage();
    void handlePutStartMessage(const std::string& id, const std::string& rawName, uint64_t size);
    void handlePutEndMessage(const std::string& id);
    void handleGetMessage(const std::string& id, const std::string& name);
    void handleCancelMessage(const std::string& id);
    void handleOpenDirMessage();
    void handleClipImgStartMessage(const std::string& id, uint64_t size);
    void handleClipImgEndMessage(const std::string& id);

    void sendText(const std::string& payload);
    void sendError(const std::string& id, const char* code, const std::string& message);
    std::string buildListResponseLocked() const;
    void abortUploadLocked();
    void resetClipImageLocked();
    void stopDownloadLocked();

    std::filesystem::path m_transferDir;
    uint64_t m_maxFileBytes = kDefaultMaxFileBytes;
    Callbacks m_callbacks;

    mutable std::mutex m_mutex;

    bool m_uploadActive = false;
    std::string m_uploadId;
    std::string m_uploadFinalName;
    std::filesystem::path m_uploadFinalPath;
    std::filesystem::path m_uploadPartPath;
    std::ofstream m_uploadStream;
    uint64_t m_uploadExpected = 0;
    uint64_t m_uploadReceived = 0;

    struct ClipImgState {
        bool active = false;
        std::string id;
        uint64_t expectedSize = 0;
        std::vector<uint8_t> buffer;
    };
    ClipImgState m_clipImg;

    std::thread m_downloadThread;
    std::atomic<bool> m_downloadActive{false};
    std::atomic<bool> m_downloadCancel{false};
    std::atomic<bool> m_shutdown{false};
    std::string m_downloadId;
};
