#include "file_transfer.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <chrono>
#include <climits>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

namespace {

using json = nlohmann::json;

constexpr const char* kPartSuffix = ".campusdesk.part";
constexpr size_t kBackpressureLimitBytes = 512 * 1024;
constexpr DWORD kBackpressureSleepMs = 2;

std::string wideToUtf8(const std::wstring& wide) {
    if (wide.empty() || wide.size() > static_cast<size_t>(INT_MAX)) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), len,
                        nullptr, nullptr);
    return out;
}

bool utf8ToWideChecked(const std::string& utf8, std::wstring& out) {
    out.clear();
    if (utf8.empty() || utf8.size() > static_cast<size_t>(INT_MAX)) return false;
    const int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                        static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return false;
    out.assign(static_cast<size_t>(len), L'\0');
    const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                                            static_cast<int>(utf8.size()), out.data(), len);
    if (written <= 0) return false;
    out.resize(static_cast<size_t>(written));
    return true;
}

std::wstring utf8ToWide(const std::string& utf8) {
    std::wstring wide;
    if (!utf8ToWideChecked(utf8, wide)) return {};
    return wide;
}

std::filesystem::path utf8ToPath(const std::string& utf8) {
    return std::filesystem::path(utf8ToWide(utf8));
}

std::string pathToUtf8(const std::filesystem::path& p) {
    return wideToUtf8(p.wstring());
}

bool endsWith(const std::string& value, const std::string& suffix) {
    return value.size() >= suffix.size() &&
           value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string dumpJson(const json& j) {
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

std::string stringField(const json& j, const char* key) {
    const auto it = j.find(key);
    if (it == j.end() || !it->is_string()) return {};
    return it->get<std::string>();
}

uint64_t u64Field(const json& j, const char* key, uint64_t def) {
    const auto it = j.find(key);
    if (it == j.end()) return def;
    const json& v = *it;
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer()) {
        const int64_t signedValue = v.get<int64_t>();
        return signedValue < 0 ? 0 : static_cast<uint64_t>(signedValue);
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        if (!(d > 0.0)) return 0;
        if (d >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
            return std::numeric_limits<uint64_t>::max();
        }
        return static_cast<uint64_t>(d);
    }
    return def;
}

int64_t fileTimeToUnixSeconds(const FILETIME& ft) {
    ULARGE_INTEGER value;
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ull;
    if (value.QuadPart <= kEpochDiff100ns) return 0;
    return static_cast<int64_t>((value.QuadPart - kEpochDiff100ns) / 10000000ull);
}

bool pathExists(const std::filesystem::path& p) {
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    if (ec) return false;
    return st.type() != std::filesystem::file_type::not_found &&
           st.type() != std::filesystem::file_type::none;
}

std::filesystem::path stripTrailingSeparators(std::filesystem::path p) {
    std::wstring s = p.wstring();
    while (s.size() > 1) {
        const wchar_t c = s.back();
        if (c != L'\\' && c != L'/') break;
        if (s.size() == 3 && s[1] == L':') break;
        s.pop_back();
    }
    return std::filesystem::path(s);
}

bool isDirectChildPath(const std::filesystem::path& candidate,
                       const std::filesystem::path& dir) {
    const std::filesystem::path cand = candidate.lexically_normal();
    const std::filesystem::path dirNorm = dir.lexically_normal();
    if (cand.filename().empty()) return false;
    return stripTrailingSeparators(cand.parent_path()) == stripTrailingSeparators(dirNorm);
}

std::string candidateWithIndex(const std::string& safeName, int index) {
    std::string stem = safeName;
    std::string ext;
    const size_t dot = safeName.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        stem = safeName.substr(0, dot);
        ext = safeName.substr(dot);
    }
    return stem + " (" + std::to_string(index) + ")" + ext;
}

std::wstring upperAscii(std::wstring value) {
    for (wchar_t& c : value) {
        if (c >= L'a' && c <= L'z') c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    return value;
}

bool isReservedDeviceName(const std::wstring& name) {
    std::wstring base = name;
    const size_t dot = base.find(L'.');
    if (dot != std::wstring::npos) base.resize(dot);
    while (!base.empty() && (base.back() == L' ' || base.back() == L'.')) base.pop_back();
    base = upperAscii(std::move(base));

    if (base == L"CON" || base == L"PRN" || base == L"AUX" || base == L"NUL" ||
        base == L"CONIN$" || base == L"CONOUT$") {
        return true;
    }
    if (base.size() == 4 &&
        (base.compare(0, 3, L"COM") == 0 || base.compare(0, 3, L"LPT") == 0)) {
        return base[3] >= L'1' && base[3] <= L'9';
    }
    return false;
}

} // namespace

std::filesystem::path FileTransferManager::defaultTransferDir() {
    PWSTR known = nullptr;
    std::filesystem::path downloads;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &known))) {
        if (known && known[0] != L'\0') downloads = std::filesystem::path(known);
    }
    if (known) CoTaskMemFree(known);
    if (!downloads.empty()) return downloads / L"CampusDesk";

    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return std::filesystem::path(std::wstring(buf, n)) / L"Downloads" / L"CampusDesk";
    }

    std::error_code ec;
    const std::filesystem::path temp = std::filesystem::temp_directory_path(ec);
    if (!ec && !temp.empty()) return temp / L"CampusDesk";
    return std::filesystem::path(L"CampusDesk");
}

std::string FileTransferManager::sanitizeFilename(const std::string& rawName) {
    std::wstring wide;
    if (!utf8ToWideChecked(rawName, wide)) return {};
    if (wide.empty() || wide.size() > 255) return {};
    if (wide == L"." || wide == L"..") return {};
    if (wide.back() == L'.' || wide.back() == L' ') return {};

    for (const wchar_t ch : wide) {
        if (ch < 0x20 || (ch >= 0x7F && ch <= 0x9F)) return {};
        if (ch == L'/' || ch == L'\\' || ch == L':' || ch == L'*' || ch == L'?' ||
            ch == L'"' || ch == L'<' || ch == L'>' || ch == L'|') {
            return {};
        }
    }
    if (isReservedDeviceName(wide)) return {};
    return rawName;
}

bool FileTransferManager::resolveUniqueFinalPath(const std::filesystem::path& dir,
                                                 const std::string& safeName,
                                                 std::string* outFinalName,
                                                 std::filesystem::path* outFinalPath) {
    if (safeName.empty()) return false;
    for (int i = 0; i < 100000; ++i) {
        std::string candidateName = (i == 0) ? safeName : candidateWithIndex(safeName, i);
        std::filesystem::path candidatePath = dir / utf8ToPath(candidateName);
        if (!pathExists(candidatePath)) {
            if (outFinalName) *outFinalName = std::move(candidateName);
            if (outFinalPath) *outFinalPath = std::move(candidatePath);
            return true;
        }
    }
    return false;
}

bool FileTransferManager::runSelfTest(std::string* error) {
    auto fail = [&](const std::string& message) {
        if (error) *error = message;
        return false;
    };

    struct SanitizeCase {
        const char* input;
        const char* expected;
    };
    const SanitizeCase cases[] = {
        {"report.pdf", "report.pdf"},
        {"photo (1).jpg", "photo (1).jpg"},
        {"console.txt", "console.txt"},
        {"../evil.txt", ""},
        {"..\\evil.txt", ""},
        {"dir/file.txt", ""},
        {"dir\\file.txt", ""},
        {"C:evil.txt", ""},
        {"..", ""},
        {".", ""},
        {"", ""},
        {"CON", ""},
        {"con.txt", ""},
        {"NUL", ""},
        {"COM1.log", ""},
        {"LPT9", ""},
        {"trailing.", ""},
        {"trailing ", ""},
        {"bad\nname.txt", ""},
        {"bad\x7fname.txt", ""},
    };
    for (const SanitizeCase& c : cases) {
        const std::string got = sanitizeFilename(c.input);
        if (got != c.expected) {
            return fail(std::string("sanitizeFilename('") + c.input + "') returned '" + got + "'");
        }
    }

    const char* cjk = "\xE4\xBD\xA0\xE5\xA5\xBD.txt";
    if (sanitizeFilename(cjk) != cjk) return fail("sanitizeFilename rejected valid UTF-8 name");

    std::error_code ec;
    const std::filesystem::path tempRoot = std::filesystem::temp_directory_path(ec);
    if (ec) return fail("temp_directory_path failed: " + ec.message());

    const std::wstring unique =
        L"campusdesk_ft_selftest_" +
        std::to_wstring(static_cast<unsigned long long>(GetCurrentProcessId())) + L"_" +
        std::to_wstring(static_cast<unsigned long long>(GetTickCount64()));
    const std::filesystem::path dir = tempRoot / unique;
    std::filesystem::create_directories(dir, ec);
    if (ec) return fail("failed to create temp dir: " + ec.message());

    auto cleanup = [&]() {
        std::error_code rmEc;
        std::filesystem::remove_all(dir, rmEc);
    };
    auto touch = [&](const std::string& name) -> bool {
        std::ofstream out(dir / utf8ToPath(name), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;
        out.write("x", 1);
        return static_cast<bool>(out);
    };

    if (!touch("photo.jpg") || !touch("photo (1).jpg")) {
        cleanup();
        return fail("failed to create dedup test files");
    }

    std::string resolvedName;
    std::filesystem::path resolvedPath;
    if (!resolveUniqueFinalPath(dir, "photo.jpg", &resolvedName, &resolvedPath) ||
        resolvedName != "photo (2).jpg" ||
        resolvedPath != dir / utf8ToPath("photo (2).jpg")) {
        cleanup();
        return fail("unique filename dedup failed (got '" + resolvedName + "')");
    }
    if (!pathExists(dir / utf8ToPath("photo.jpg")) ||
        !pathExists(dir / utf8ToPath("photo (1).jpg"))) {
        cleanup();
        return fail("existing files were not preserved during dedup test");
    }
    if (!resolveUniqueFinalPath(dir, "fresh.txt", &resolvedName, &resolvedPath) ||
        resolvedName != "fresh.txt") {
        cleanup();
        return fail("unique filename returned a needless suffix");
    }
    if (!resolveUniqueFinalPath(dir, "photo (1).jpg", &resolvedName, &resolvedPath) ||
        resolvedName != "photo (1) (1).jpg") {
        cleanup();
        return fail("unique filename dedup for existing suffix name failed");
    }

    cleanup();
    if (error) error->clear();
    return true;
}

FileTransferManager::FileTransferManager(std::filesystem::path transferDir,
                                         uint64_t maxFileBytes, Callbacks callbacks)
    : m_transferDir(std::move(transferDir)),
      m_maxFileBytes(maxFileBytes),
      m_callbacks(std::move(callbacks)) {}

FileTransferManager::~FileTransferManager() {
    shutdown();
}

std::string FileTransferManager::displayDirUtf8() const {
    PWSTR known = nullptr;
    std::filesystem::path downloads;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &known))) {
        if (known && known[0] != L'\0') downloads = std::filesystem::path(known);
    }
    if (known) CoTaskMemFree(known);

    if (!downloads.empty()) {
        const std::filesystem::path rel =
            m_transferDir.lexically_normal().lexically_relative(downloads.lexically_normal());
        if (!rel.empty()) {
            bool escapes = false;
            bool hasPart = false;
            std::wstring display = L"Downloads";
            for (const auto& part : rel) {
                const std::wstring segment = part.wstring();
                if (segment.empty() || segment == L".") continue;
                if (segment == L".." || segment.find(L':') != std::wstring::npos ||
                    segment == L"\\" || segment == L"/") {
                    escapes = true;
                    break;
                }
                hasPart = true;
                display += L"\\";
                display += segment;
            }
            if (!escapes && hasPart) return wideToUtf8(display);
        }
    }
    return pathToUtf8(m_transferDir);
}

void FileTransferManager::sendText(const std::string& payload) {
    if (!m_callbacks.sendText) return;
    try {
        m_callbacks.sendText(payload);
    } catch (...) {
    }
}

void FileTransferManager::sendError(const std::string& id, const char* code,
                                    const std::string& message) {
    try {
        json j;
        j["t"] = "f_err";
        j["id"] = id;
        j["code"] = code;
        j["message"] = message;
        sendText(dumpJson(j));
    } catch (...) {
    }
}

void FileTransferManager::abortUploadLocked() {
    if (m_uploadStream.is_open()) m_uploadStream.close();
    m_uploadStream.clear();
    if (!m_uploadPartPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(m_uploadPartPath, ec);
    }
    m_uploadActive = false;
    m_uploadId.clear();
    m_uploadFinalName.clear();
    m_uploadFinalPath.clear();
    m_uploadPartPath.clear();
    m_uploadExpected = 0;
    m_uploadReceived = 0;
}

void FileTransferManager::resetClipImageLocked() {
    m_clipImg.active = false;
    m_clipImg.id.clear();
    m_clipImg.expectedSize = 0;
    m_clipImg.buffer.clear();
    m_clipImg.buffer.shrink_to_fit();
}

void FileTransferManager::stopDownloadLocked() {
    m_downloadCancel.store(true, std::memory_order_relaxed);
    if (m_downloadThread.joinable()) m_downloadThread.join();
    m_downloadActive.store(false, std::memory_order_relaxed);
    m_downloadId.clear();
    m_downloadCancel.store(false, std::memory_order_relaxed);
}

std::string FileTransferManager::buildListResponseLocked() const {
    struct Item {
        std::string name;
        uint64_t size = 0;
        int64_t mtime = 0;
    };
    std::vector<Item> items;

    std::error_code ec;
    std::filesystem::directory_iterator it(
        m_transferDir, std::filesystem::directory_options::skip_permission_denied, ec);
    if (!ec) {
        const std::filesystem::directory_iterator end;
        while (it != end) {
            const std::filesystem::directory_entry& entry = *it;
            const std::filesystem::path& p = entry.path();

            std::error_code statusEc;
            const auto st = entry.symlink_status(statusEc);
            if (!statusEc && !std::filesystem::is_symlink(st) &&
                std::filesystem::is_regular_file(st)) {
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) {
                    const DWORD attrs = fad.dwFileAttributes;
                    if ((attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0) {
                        const std::string name = pathToUtf8(p.filename());
                        if (!name.empty() && !endsWith(name, kPartSuffix)) {
                            Item item;
                            item.name = name;
                            item.size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                                        static_cast<uint64_t>(fad.nFileSizeLow);
                            item.mtime = fileTimeToUnixSeconds(fad.ftLastWriteTime);
                            items.push_back(std::move(item));
                        }
                    }
                }
            }

            it.increment(ec);
            if (ec) break;
        }
    }

    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) {
        if (a.mtime != b.mtime) return a.mtime > b.mtime;
        return a.name < b.name;
    });

    json j;
    j["t"] = "f_list_res";
    j["dir"] = displayDirUtf8();
    j["maxBytes"] = m_maxFileBytes;
    j["files"] = json::array();
    for (const Item& item : items) {
        json fj;
        fj["name"] = item.name;
        fj["size"] = item.size;
        fj["mtime"] = item.mtime;
        j["files"].push_back(std::move(fj));
    }
    return dumpJson(j);
}

void FileTransferManager::handleTextMessage(const std::string& text) {
    if (m_shutdown.load(std::memory_order_relaxed)) return;
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return;

    const std::string t = stringField(j, "t");
    if (t == "f_list") {
        handleListMessage();
    } else if (t == "f_put_start") {
        handlePutStartMessage(stringField(j, "id"), stringField(j, "name"),
                              u64Field(j, "size", 0));
    } else if (t == "f_put_end") {
        handlePutEndMessage(stringField(j, "id"));
    } else if (t == "f_get") {
        handleGetMessage(stringField(j, "id"), stringField(j, "name"));
    } else if (t == "f_cancel") {
        handleCancelMessage(stringField(j, "id"));
    } else if (t == "f_open_dir") {
        handleOpenDirMessage();
    } else if (t == "clip_img_start") {
        handleClipImgStartMessage(stringField(j, "id"), u64Field(j, "size", 0));
    } else if (t == "clip_img_end") {
        handleClipImgEndMessage(stringField(j, "id"));
    }
}

void FileTransferManager::handleBinaryMessage(const uint8_t* data, size_t size) {
    if (!data || size == 0) return;
    if (m_shutdown.load(std::memory_order_relaxed)) return;

    std::string errId;
    const char* errCode = nullptr;
    std::string errMsg;
    std::string clipSent;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown.load(std::memory_order_relaxed)) return;

        if (m_clipImg.active) {
            if (static_cast<uint64_t>(size) > m_clipImg.expectedSize - m_clipImg.buffer.size()) {
                const std::string clipId = m_clipImg.id;
                resetClipImageLocked();
                try {
                    json done;
                    done["t"] = "clip_img_done";
                    done["id"] = clipId;
                    done["ok"] = false;
                    done["message"] = "Image exceeded declared size";
                    clipSent = dumpJson(done);
                } catch (...) {
                }
            } else {
                m_clipImg.buffer.insert(m_clipImg.buffer.end(), data, data + size);
            }
        } else {
            if (!m_uploadActive) return;

            if (static_cast<uint64_t>(size) > m_uploadExpected - m_uploadReceived) {
                errId = m_uploadId;
                errCode = "size_mismatch";
                errMsg = "Upload exceeded declared file size";
                abortUploadLocked();
            } else {
                m_uploadStream.write(reinterpret_cast<const char*>(data),
                                     static_cast<std::streamsize>(size));
                if (!m_uploadStream) {
                    errId = m_uploadId;
                    errCode = "io_error";
                    errMsg = "Failed to write upload data";
                    abortUploadLocked();
                } else {
                    m_uploadReceived += static_cast<uint64_t>(size);
                }
            }
        }
    }
    if (!clipSent.empty()) sendText(clipSent);
    if (errCode) sendError(errId, errCode, errMsg);
}

void FileTransferManager::handleChannelClosed() {
    std::lock_guard<std::mutex> lock(m_mutex);
    abortUploadLocked();
    resetClipImageLocked();
    stopDownloadLocked();
}

void FileTransferManager::shutdown() {
    m_shutdown.store(true, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(m_mutex);
    abortUploadLocked();
    resetClipImageLocked();
    stopDownloadLocked();
}

void FileTransferManager::handleListMessage() {
    std::string payload;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown.load(std::memory_order_relaxed)) return;
        payload = buildListResponseLocked();
    }
    sendText(payload);
}

void FileTransferManager::handlePutStartMessage(const std::string& id,
                                                const std::string& rawName, uint64_t size) {
    std::string ackPayload;
    std::string errCode;
    std::string errMsg;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown.load(std::memory_order_relaxed)) return;

        if (m_uploadActive) {
            errCode = "busy";
            errMsg = "Another upload is already in progress";
        } else if (m_clipImg.active) {
            errCode = "busy";
            errMsg = "A clipboard image transfer is already in progress";
        } else if (size > m_maxFileBytes) {
            errCode = "too_large";
            errMsg = "File exceeds the maximum allowed size";
        } else {
            const std::string safeName = sanitizeFilename(rawName);
            if (safeName.empty()) {
                errCode = "invalid_name";
                errMsg = "Filename is invalid";
            } else {
                std::error_code ec;
                std::filesystem::create_directories(m_transferDir, ec);
                if (ec) {
                    errCode = "io_error";
                    errMsg = "Failed to create transfer directory";
                } else {
                    std::string finalName;
                    std::filesystem::path finalPath;
                    if (!resolveUniqueFinalPath(m_transferDir, safeName, &finalName, &finalPath)) {
                        errCode = "io_error";
                        errMsg = "Failed to allocate a unique filename";
                    } else {
                        const std::filesystem::path partPath(
                            finalPath.wstring() + utf8ToWide(kPartSuffix));
                        m_uploadStream.clear();
                        m_uploadStream.open(partPath, std::ios::binary | std::ios::trunc);
                        if (!m_uploadStream.is_open()) {
                            m_uploadStream.clear();
                            std::error_code rmEc;
                            std::filesystem::remove(partPath, rmEc);
                            errCode = "io_error";
                            errMsg = "Failed to open partial file for writing";
                        } else {
                            m_uploadActive = true;
                            m_uploadId = id;
                            m_uploadFinalName = finalName;
                            m_uploadFinalPath = finalPath;
                            m_uploadPartPath = partPath;
                            m_uploadExpected = size;
                            m_uploadReceived = 0;

                            json ack;
                            ack["t"] = "f_put_ack";
                            ack["id"] = id;
                            ack["savedAs"] = finalName;
                            ack["chunkSize"] = static_cast<uint64_t>(kChunkSize);
                            ackPayload = dumpJson(ack);
                        }
                    }
                }
            }
        }
    }
    if (!errCode.empty()) {
        sendError(id, errCode.c_str(), errMsg);
    } else if (!ackPayload.empty()) {
        sendText(ackPayload);
    }
}

void FileTransferManager::handlePutEndMessage(const std::string& id) {
    bool failed = false;
    std::string errCode;
    std::string errMsg;
    bool completed = false;
    std::string donePayload;
    std::string finalName;
    uint64_t finalSize = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown.load(std::memory_order_relaxed)) return;

        if (!m_uploadActive || m_uploadId != id) {
            failed = true;
            errCode = "io_error";
            errMsg = "No matching upload is active";
        } else if (m_uploadReceived != m_uploadExpected) {
            failed = true;
            errCode = "size_mismatch";
            errMsg = "Received " + std::to_string(m_uploadReceived) + " of " +
                     std::to_string(m_uploadExpected) + " bytes";
            abortUploadLocked();
        } else {
            if (m_uploadStream.is_open()) {
                m_uploadStream.flush();
                m_uploadStream.close();
            }
            if (m_uploadStream.fail()) {
                failed = true;
                errCode = "io_error";
                errMsg = "Failed to finalize partial file";
                abortUploadLocked();
            } else {
                std::error_code ec;
                std::filesystem::rename(m_uploadPartPath, m_uploadFinalPath, ec);
                if (ec) {
                    failed = true;
                    errCode = "io_error";
                    errMsg = "Failed to move completed file into place";
                    abortUploadLocked();
                } else {
                    finalName = m_uploadFinalName;
                    finalSize = m_uploadExpected;
                    m_uploadActive = false;
                    m_uploadId.clear();
                    m_uploadFinalName.clear();
                    m_uploadFinalPath.clear();
                    m_uploadPartPath.clear();
                    m_uploadExpected = 0;
                    m_uploadReceived = 0;
                    m_uploadStream.clear();

                    json doneJson;
                    doneJson["t"] = "f_put_done";
                    doneJson["id"] = id;
                    doneJson["name"] = finalName;
                    doneJson["size"] = finalSize;
                    donePayload = dumpJson(doneJson);
                    completed = true;
                }
            }
        }
    }

    if (failed) {
        sendError(id, errCode.c_str(), errMsg);
        return;
    }
    if (!completed) return;

    sendText(donePayload);
    if (m_callbacks.onFileReceived) {
        try {
            m_callbacks.onFileReceived(finalName, finalSize, displayDirUtf8());
        } catch (...) {
        }
    }
    handleListMessage();
}

void FileTransferManager::handleGetMessage(const std::string& id, const std::string& name) {
    if (m_shutdown.load(std::memory_order_relaxed)) return;

    if (name.empty() || name == "." || name == ".." ||
        name.find('/') != std::string::npos || name.find('\\') != std::string::npos ||
        name.find(':') != std::string::npos || sanitizeFilename(name) != name) {
        sendError(id, "invalid_name", "Filename is invalid");
        return;
    }

    const std::filesystem::path candidate = m_transferDir / utf8ToPath(name);
    if (!isDirectChildPath(candidate, m_transferDir)) {
        sendError(id, "invalid_name", "Filename is invalid");
        return;
    }

    std::error_code ec;
    const auto st = std::filesystem::symlink_status(candidate, ec);
    if (ec || st.type() == std::filesystem::file_type::not_found ||
        st.type() == std::filesystem::file_type::none ||
        std::filesystem::is_symlink(st) || !std::filesystem::is_regular_file(st)) {
        sendError(id, "not_found", "File not found");
        return;
    }

    const uint64_t fileSize = std::filesystem::file_size(candidate, ec);
    if (ec) {
        sendError(id, "not_found", "File not found");
        return;
    }
    if (fileSize > m_maxFileBytes) {
        sendError(id, "too_large", "File exceeds the maximum allowed size");
        return;
    }

    std::ifstream input(candidate, std::ios::binary);
    if (!input.is_open()) {
        sendError(id, "io_error", "Failed to open file for reading");
        return;
    }

    std::unique_lock<std::mutex> lock(m_mutex);
    if (m_shutdown.load(std::memory_order_relaxed)) return;
    if (m_downloadActive.load(std::memory_order_relaxed)) {
        lock.unlock();
        sendError(id, "busy", "Another download is already in progress");
        return;
    }
    if (m_downloadThread.joinable()) m_downloadThread.join();

    m_downloadCancel.store(false, std::memory_order_relaxed);
    m_downloadId = id;
    m_downloadActive.store(true, std::memory_order_relaxed);

    json startJson;
    startJson["t"] = "f_get_start";
    startJson["id"] = id;
    startJson["name"] = name;
    startJson["size"] = fileSize;
    startJson["chunkSize"] = static_cast<uint64_t>(kChunkSize);
    sendText(dumpJson(startJson));

    if (fileSize == 0) {
        json endJson;
        endJson["t"] = "f_get_end";
        endJson["id"] = id;
        endJson["size"] = fileSize;
        sendText(dumpJson(endJson));
        m_downloadActive.store(false, std::memory_order_relaxed);
        m_downloadId.clear();
        return;
    }

    auto sharedInput = std::make_shared<std::ifstream>(std::move(input));
    try {
        m_downloadThread = std::thread([this, id, fileSize, sharedInput]() {
            struct ActiveReset {
                std::atomic<bool>& active;
                ~ActiveReset() { active.store(false, std::memory_order_relaxed); }
            } activeReset{m_downloadActive};

            bool cancelled = false;
            bool failed = false;
            try {
                std::vector<uint8_t> buffer(kChunkSize);
                uint64_t sent = 0;
                while (sent < fileSize) {
                    if (m_downloadCancel.load(std::memory_order_relaxed) ||
                        m_shutdown.load(std::memory_order_relaxed)) {
                        cancelled = true;
                        break;
                    }
                    if (m_callbacks.bufferedAmount) {
                        while (m_callbacks.bufferedAmount() > kBackpressureLimitBytes) {
                            if (m_downloadCancel.load(std::memory_order_relaxed) ||
                                m_shutdown.load(std::memory_order_relaxed)) {
                                cancelled = true;
                                break;
                            }
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(kBackpressureSleepMs));
                        }
                        if (cancelled) break;
                    }

                    const uint64_t remaining = fileSize - sent;
                    const size_t want = static_cast<size_t>(
                        remaining < static_cast<uint64_t>(kChunkSize)
                            ? remaining
                            : static_cast<uint64_t>(kChunkSize));
                    sharedInput->read(reinterpret_cast<char*>(buffer.data()),
                                      static_cast<std::streamsize>(want));
                    const std::streamsize got = sharedInput->gcount();
                    if (got != static_cast<std::streamsize>(want)) {
                        failed = true;
                        break;
                    }
                    if (!m_callbacks.sendBinary ||
                        !m_callbacks.sendBinary(buffer.data(), want)) {
                        failed = true;
                        break;
                    }
                    sent += want;
                }

                const bool stopping = m_downloadCancel.load(std::memory_order_relaxed) ||
                                      m_shutdown.load(std::memory_order_relaxed);
                if (failed && !cancelled && !stopping) {
                    sendError(id, "io_error", "Download failed while reading or sending file");
                } else if (!failed && !cancelled && !stopping) {
                    json endJson;
                    endJson["t"] = "f_get_end";
                    endJson["id"] = id;
                    endJson["size"] = fileSize;
                    sendText(dumpJson(endJson));
                }
            } catch (...) {
            }
        });
    } catch (const std::exception&) {
        m_downloadActive.store(false, std::memory_order_relaxed);
        m_downloadId.clear();
        lock.unlock();
        sendError(id, "io_error", "Failed to start download worker");
    }
}

void FileTransferManager::handleCancelMessage(const std::string& id) {
    if (m_shutdown.load(std::memory_order_relaxed)) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_uploadActive && m_uploadId == id) {
        abortUploadLocked();
    }
    if (m_clipImg.active && m_clipImg.id == id) {
        resetClipImageLocked();
    }
    if (m_downloadActive.load(std::memory_order_relaxed) && m_downloadId == id) {
        stopDownloadLocked();
    }
}

void FileTransferManager::handleClipImgStartMessage(const std::string& id, uint64_t size) {
    std::string payload;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown.load(std::memory_order_relaxed)) return;

        if (m_uploadActive || m_clipImg.active) {
            json err;
            err["t"] = "clip_img_done";
            err["id"] = id;
            err["ok"] = false;
            err["code"] = "busy";
            err["message"] = "Another transfer is already in progress";
            payload = dumpJson(err);
        } else if (id.empty()) {
            json err;
            err["t"] = "clip_img_done";
            err["id"] = id;
            err["ok"] = false;
            err["code"] = "invalid_name";
            err["message"] = "Image id is required";
            payload = dumpJson(err);
        } else if (size == 0 || size > kMaxClipImageBytes) {
            json err;
            err["t"] = "clip_img_done";
            err["id"] = id;
            err["ok"] = false;
            err["code"] = "too_large";
            err["message"] = "Image exceeds the maximum allowed size";
            payload = dumpJson(err);
        } else {
            m_clipImg.buffer.clear();
            m_clipImg.buffer.reserve(static_cast<size_t>(size));
            m_clipImg.active = true;
            m_clipImg.id = id;
            m_clipImg.expectedSize = size;

            json ack;
            ack["t"] = "clip_img_ack";
            ack["id"] = id;
            ack["chunkSize"] = static_cast<uint64_t>(kChunkSize);
            payload = dumpJson(ack);
        }
    }
    sendText(payload);
}

void FileTransferManager::handleClipImgEndMessage(const std::string& id) {
    std::vector<uint8_t> imgBytes;
    std::string failurePayload;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_shutdown.load(std::memory_order_relaxed)) return;

        if (!m_clipImg.active || m_clipImg.id != id) {
            json err;
            err["t"] = "clip_img_done";
            err["id"] = id;
            err["ok"] = false;
            err["code"] = "invalid_id";
            err["message"] = "No matching clipboard image transfer is active";
            failurePayload = dumpJson(err);
        } else if (m_clipImg.buffer.size() != m_clipImg.expectedSize) {
            const std::string received = std::to_string(m_clipImg.buffer.size());
            const std::string expected = std::to_string(m_clipImg.expectedSize);
            resetClipImageLocked();
            json err;
            err["t"] = "clip_img_done";
            err["id"] = id;
            err["ok"] = false;
            err["code"] = "size_mismatch";
            err["message"] = "Received " + received + " of " + expected + " bytes";
            failurePayload = dumpJson(err);
        } else {
            imgBytes = std::move(m_clipImg.buffer);
            resetClipImageLocked();
        }
    }
    if (!failurePayload.empty()) {
        sendText(failurePayload);
        return;
    }

    bool ok = false;
    int w = 0;
    int h = 0;
    std::string err;
    if (m_callbacks.onClipboardImage) {
        try {
            ok = m_callbacks.onClipboardImage(imgBytes.data(), imgBytes.size(), &w, &h, &err);
        } catch (...) {
            ok = false;
            err = "Clipboard image handler failed";
        }
    } else {
        err = "Clipboard image handling is unavailable";
    }

    try {
        json done;
        done["t"] = "clip_img_done";
        done["id"] = id;
        done["ok"] = ok;
        done["w"] = ok ? w : 0;
        done["h"] = ok ? h : 0;
        if (!ok) {
            if (err.empty()) err = "Failed to place clipboard image";
            done["message"] = err;
        }
        sendText(dumpJson(done));
    } catch (...) {
    }
}

void FileTransferManager::handleOpenDirMessage() {
    std::error_code ec;
    std::filesystem::create_directories(m_transferDir, ec);
    if (ec) return;
    const std::wstring path = m_transferDir.wstring();
    if (!path.empty()) {
        ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}
