#include <windows.h>
#include <shellapi.h>
#include <objbase.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>
#include <rtc/rtc.hpp>

#include "capture/dxgi_capture.h"
#include "encode/mf_encoder.h"
#include "input/win_input.h"
#include "rtc/rtc_session.h"
#include "transfer/file_transfer.h"
#include "ui/tray_icon.h"

namespace {

using Clock = std::chrono::steady_clock;

struct Options {
    std::string server = "ws://127.0.0.1:8080/ws";
    std::string token = "campusdesk";
    std::string hostId;
    std::string hostName;
    std::string mode = "crisp";
    int fps = 60;
    int bitrate = 12000;
    bool bitrateExplicit = false;
    int maxQp = -1;
    int monitor = 0;
    int maxClients = 2;
    std::string transferDir;
    int maxFileMb = 500;
    std::vector<std::string> stun;
    bool selfTest = false;
    bool verbose = false;
    bool notify = true;
    bool enableTray = true;
    bool allowMultiple = false;
    bool insecureTls = false;
    std::string caCert;
};

std::atomic<bool> g_running{true};
std::mutex g_logMutex;
std::mutex g_diagMutex;
FILE* g_diagFile = nullptr;
std::string g_diagPath;
uint64_t g_diagBytes = 0;
constexpr uint64_t kMaxDiagLogBytes = 20ull * 1024ull * 1024ull; // 20 MiB rotation cap

BOOL WINAPI ctrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT || type == CTRL_CLOSE_EVENT ||
        type == CTRL_SHUTDOWN_EVENT || type == CTRL_LOGOFF_EVENT) {
        g_running.store(false);
        return TRUE;
    }
    return FALSE;
}

void logLine(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::printf("[host %02u:%02u:%02u.%03u] %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                buf);
    std::fflush(stdout);
}

// Lightweight append-only diagnostic flight recorder (logs/host_diag.log)
// with simple single-backup size rotation so long-running sessions stay bounded.
void rotateDiagLocked() {
    if (g_diagPath.empty()) return;
    if (g_diagFile) {
        std::fflush(g_diagFile);
        std::fclose(g_diagFile);
        g_diagFile = nullptr;
    }
    std::error_code ec;
    const std::string backupPath = g_diagPath + ".1";
    std::filesystem::remove(backupPath, ec);
    ec.clear();
    std::filesystem::rename(g_diagPath, backupPath, ec);
    g_diagFile = std::fopen(g_diagPath.c_str(), "wb");
    g_diagBytes = 0;
}

void diagOpen(const char* path) {
    std::error_code ec;
    std::filesystem::create_directories("logs", ec);
    std::lock_guard<std::mutex> lock(g_diagMutex);
    if (g_diagFile) {
        std::fclose(g_diagFile);
        g_diagFile = nullptr;
    }
    g_diagPath = path ? path : "";
    g_diagBytes = 0;
    if (g_diagPath.empty()) return;
    ec.clear();
    const auto existingSize = std::filesystem::file_size(g_diagPath, ec);
    if (!ec && existingSize >= kMaxDiagLogBytes) {
        rotateDiagLocked();
        return;
    }
    g_diagBytes = ec ? 0 : static_cast<uint64_t>(existingSize);
    g_diagFile = std::fopen(g_diagPath.c_str(), "ab");
}

void diagClose() {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    if (g_diagFile) {
        std::fflush(g_diagFile);
        std::fclose(g_diagFile);
        g_diagFile = nullptr;
    }
}

void diagWriteLine(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2304];
    const int written =
        std::snprintf(line, sizeof(line), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s\n",
                      static_cast<unsigned>(st.wYear), static_cast<unsigned>(st.wMonth),
                      static_cast<unsigned>(st.wDay), static_cast<unsigned>(st.wHour),
                      static_cast<unsigned>(st.wMinute), static_cast<unsigned>(st.wSecond),
                      static_cast<unsigned>(st.wMilliseconds), msg);
    const size_t lineLen =
        written > 0 ? std::min<size_t>(static_cast<size_t>(written), sizeof(line) - 1) : 0;
    std::lock_guard<std::mutex> lock(g_diagMutex);
    if (!g_diagFile) return;
    if (g_diagBytes + lineLen >= kMaxDiagLogBytes) {
        rotateDiagLocked();
        if (!g_diagFile) return;
    }
    std::fputs(line, g_diagFile);
    std::fflush(g_diagFile);
    g_diagBytes += lineLen;
}

struct DiagWindow {
    uint64_t capOk = 0;
    uint64_t capTimeout = 0;
    uint64_t capAccessLost = 0;
    uint64_t capErr = 0;
    uint64_t encOk = 0;
    uint64_t encFail = 0;
    uint64_t encEmpty = 0;
    uint64_t sentFrames = 0;
    uint64_t sentKf = 0;
    uint64_t idleKeepalive = 0;
    uint64_t sentBytes = 0;
    uint64_t maxFrameBytes = 0;
    uint64_t capMsCount = 0;
    double capMsSum = 0.0;
    double capMsMax = 0.0;
    uint64_t convMsCount = 0;
    double convMsSum = 0.0;
    double convMsMax = 0.0;
    uint64_t encMsCount = 0;
    double encMsSum = 0.0;
    double encMsMax = 0.0;
    double maxLoopGapMs = 0.0;
    uint64_t nackRecv = 0;
    uint64_t rtpSent = 0;
    uint64_t maxRtpBytes = 0;
};

std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                     nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), needed,
                        nullptr, nullptr);
    return out;
}

std::wstring utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), needed);
    return out;
}

std::wstring formatByteSize(uint64_t bytes) {
    char buf[64];
    if (bytes < 1024ull) {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    } else if (bytes < 1024ull * 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.1f KB", static_cast<double>(bytes) / 1024.0);
    } else if (bytes < 1024ull * 1024ull * 1024ull) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / (1024.0 * 1024.0));
    } else {
        std::snprintf(buf, sizeof(buf), "%.2f GB",
                      static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0));
    }
    return utf8ToWide(buf);
}

std::atomic<unsigned> g_notifyIconId{1};

void copyWideTruncated(wchar_t* dst, size_t dstCount, const std::wstring& src) {
    if (dstCount == 0) return;
    wcsncpy_s(dst, dstCount, src.c_str(), _TRUNCATE);
}

// Shows a tray balloon notification on a detached short-lived thread so the
// capture/encode loop never blocks on Shell_NotifyIconW.
void showDesktopNotification(const std::wstring& title, const std::wstring& body, bool warning) {
    try {
        std::thread([title, body, warning]() {
            HWND hwnd = CreateWindowExW(0, L"STATIC", L"CampusDeskNotify", 0, 0, 0, 0, 0,
                                        HWND_MESSAGE, nullptr, nullptr, nullptr);
            if (!hwnd) return;
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = g_notifyIconId.fetch_add(1, std::memory_order_relaxed);
            nid.uFlags = NIF_ICON | NIF_INFO | NIF_TIP;
            nid.hIcon = LoadIconW(nullptr, warning ? IDI_WARNING : IDI_INFORMATION);
            if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
            copyWideTruncated(nid.szTip, sizeof(nid.szTip) / sizeof(nid.szTip[0]), L"CampusDesk");
            copyWideTruncated(nid.szInfoTitle,
                              sizeof(nid.szInfoTitle) / sizeof(nid.szInfoTitle[0]), title);
            copyWideTruncated(nid.szInfo, sizeof(nid.szInfo) / sizeof(nid.szInfo[0]), body);
            nid.dwInfoFlags = warning ? NIIF_WARNING : NIIF_INFO;
            Shell_NotifyIconW(NIM_ADD, &nid);
            for (int i = 0; i < 60 && g_running.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            Shell_NotifyIconW(NIM_DELETE, &nid);
            DestroyWindow(hwnd);
        }).detach();
    } catch (...) {
    }
}

std::wstring getComputerNameW() {
    wchar_t buf[256];
    DWORD len = static_cast<DWORD>(sizeof(buf) / sizeof(buf[0]));
    if (GetComputerNameW(buf, &len) && len > 0) {
        return std::wstring(buf, len);
    }
    return L"Windows Host";
}

// Retrieves the command line as UTF-16 and converts it to UTF-8 so non-ASCII
// arguments (e.g. Chinese --name values) survive regardless of console codepage.
void getUtf8Args(int argc, char** argv, std::vector<std::string>& out) {
    out.clear();
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv && wargc > 0) {
        out.reserve(static_cast<size_t>(wargc));
        for (int i = 0; i < wargc; ++i) {
            out.push_back(wideToUtf8(std::wstring(wargv[i])));
        }
        LocalFree(wargv);
        return;
    }
    if (wargv) LocalFree(wargv);
    out.reserve(static_cast<size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        out.emplace_back(argv[i] ? argv[i] : "");
    }
}

std::string sanitizeHostId(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char c : input) {
        if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.') {
            out.push_back(static_cast<char>(c));
        } else if (c == '-' || c == ' ') {
            if (!out.empty() && out.back() != '-') out.push_back('-');
        } else {
            if (!out.empty() && out.back() != '-') out.push_back('-');
        }
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    while (!out.empty() && (out.front() == '-' || out.front() == '.')) out.erase(out.begin());
    if (out.empty()) out = "host";
    return out;
}

std::string safeDump(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

std::string trim(const std::string& s) {
    size_t a = 0;
    size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n'))
        --b;
    return s.substr(a, b - a);
}

std::vector<IceServerConfig> parseIceServersJson(const nlohmann::json& arr) {
    std::vector<IceServerConfig> out;
    if (!arr.is_array()) return out;
    auto addUrl = [&out](const std::string& url, const std::string& username,
                         const std::string& credential) {
        if (!url.empty()) out.push_back(IceServerConfig{url, username, credential});
    };
    for (const auto& entry : arr) {
        if (entry.is_string()) {
            addUrl(entry.get<std::string>(), "", "");
        } else if (entry.is_object() && entry.contains("urls")) {
            const std::string username = entry.contains("username") && entry["username"].is_string()
                                             ? entry["username"].get<std::string>()
                                             : std::string();
            const std::string credential =
                entry.contains("credential") && entry["credential"].is_string()
                    ? entry["credential"].get<std::string>()
                    : std::string();
            const auto& urls = entry["urls"];
            if (urls.is_string()) {
                addUrl(urls.get<std::string>(), username, credential);
            } else if (urls.is_array()) {
                for (const auto& u : urls) {
                    if (!u.is_string()) continue;
                    addUrl(u.get<std::string>(), username, credential);
                }
            }
        }
    }
    return out;
}

void printUsage(const char* exe) {
    std::printf(
        "Usage: %s [options]\n"
        "  --server <url>     Signaling WebSocket URL (default ws://127.0.0.1:8080/ws)\n"
        "  --token <token>    Shared auth token (default campusdesk)\n"
        "  --host-id <id>     Host ID (default sanitized computer name)\n"
        "  --name <name>      Display name (default computer name)\n"
        "  --mode <mode>      Encoder mode: crisp (PeakVbr, 12000 kbps) or balanced (Cbr, 4000 kbps) (default crisp)\n"
        "  --fps <n>          Target frame rate (default 60)\n"
        "  --bitrate <kbps>   Target bitrate in kbps (default 12000 crisp / 4000 balanced)\n"
        "  --max-qp <n>       Maximum QP 0-51 (default 24 crisp / 0 balanced)\n"
        "  --monitor <index>  Monitor index to capture (default 0)\n"
        "  --max-clients <n>  Maximum concurrent clients, 1-16 (default 2)\n"
        "  --transfer-dir <path> Directory for received files (default system transfer folder)\n"
        "  --max-file-mb <n>  Maximum accepted file size in MB, 1-2048 (default 500)\n"
        "  --no-notify        Disable Windows desktop tray notifications\n"
        "  --no-tray          Disable persistent system tray icon and single-instance guard\n"
        "  --allow-multiple   Allow multiple host instances (skip single-instance mutex)\n"
        "  --stun <url[,url]> STUN server(s), repeatable (default none)\n"
        "  --insecure-tls     Skip TLS certificate verification for wss:// (default false)\n"
        "  --ca-cert <path>   PEM file with CA certificate to trust for wss://\n"
        "  --self-test        Run offline capture/encoder/keymap diagnostics (1.5s)\n"
        "  --verbose          Enable verbose libdatachannel/DTLS logging\n"
        "  --help             Show this help\n",
        exe);
}

bool parseArgs(int argc, char** argv, Options& opt) {
    const std::wstring computerW = getComputerNameW();
    const std::string computerUtf8 = wideToUtf8(computerW);
    opt.hostName = computerUtf8.empty() ? "Windows Host" : computerUtf8;
    opt.hostId = sanitizeHostId(opt.hostName);

    auto splitStun = [&](const std::string& value) {
        size_t start = 0;
        while (start <= value.size()) {
            size_t comma = value.find(',', start);
            std::string item = trim(value.substr(
                start, comma == std::string::npos ? std::string::npos : comma - start));
            if (!item.empty()) opt.stun.push_back(item);
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    };

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        std::string value;
        bool hasValue = false;
        size_t eq = arg.find('=');
        if (arg.rfind("--", 0) == 0 && eq != std::string::npos) {
            value = arg.substr(eq + 1);
            arg = arg.substr(0, eq);
            hasValue = true;
        }
        auto needValue = [&]() -> bool {
            if (hasValue) return true;
            if (i + 1 >= argc) {
                std::printf("Missing value for %s\n", arg.c_str());
                return false;
            }
            value = argv[++i];
            return true;
        };

        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0]);
            std::exit(0);
        } else if (arg == "--self-test") {
            opt.selfTest = true;
        } else if (arg == "--verbose") {
            opt.verbose = true;
        } else if (arg == "--server") {
            if (!needValue()) return false;
            opt.server = value;
        } else if (arg == "--token") {
            if (!needValue()) return false;
            opt.token = value;
        } else if (arg == "--host-id") {
            if (!needValue()) return false;
            opt.hostId = sanitizeHostId(value);
        } else if (arg == "--name") {
            if (!needValue()) return false;
            opt.hostName = value;
        } else if (arg == "--mode") {
            if (!needValue()) return false;
            std::string lowered = value;
            for (char& c : lowered) {
                if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
            }
            if (lowered != "crisp" && lowered != "balanced") {
                std::printf("Invalid --mode value: %s (expected crisp or balanced)\n", value.c_str());
                return false;
            }
            opt.mode = lowered;
        } else if (arg == "--fps") {
            if (!needValue()) return false;
            opt.fps = std::clamp(std::atoi(value.c_str()), 1, 240);
        } else if (arg == "--bitrate") {
            if (!needValue()) return false;
            opt.bitrate = std::clamp(std::atoi(value.c_str()), 100, 200000);
            opt.bitrateExplicit = true;
        } else if (arg == "--max-qp") {
            if (!needValue()) return false;
            opt.maxQp = std::clamp(std::atoi(value.c_str()), 0, 51);
        } else if (arg == "--monitor") {
            if (!needValue()) return false;
            opt.monitor = std::atoi(value.c_str());
        } else if (arg == "--max-clients") {
            if (!needValue()) return false;
            opt.maxClients = std::clamp(std::atoi(value.c_str()), 1, 16);
        } else if (arg == "--transfer-dir") {
            if (!needValue()) return false;
            opt.transferDir = value;
        } else if (arg == "--max-file-mb") {
            if (!needValue()) return false;
            opt.maxFileMb = std::clamp(std::atoi(value.c_str()), 1, 2048);
        } else if (arg == "--no-notify") {
            opt.notify = false;
        } else if (arg == "--no-tray") {
            opt.enableTray = false;
        } else if (arg == "--allow-multiple") {
            opt.allowMultiple = true;
        } else if (arg == "--stun") {
            if (!needValue()) return false;
            splitStun(value);
        } else if (arg == "--insecure-tls") {
            opt.insecureTls = true;
        } else if (arg == "--ca-cert") {
            if (!needValue()) return false;
            opt.caCert = value;
        } else {
            std::printf("Unknown option: %s\n", arg.c_str());
            printUsage(argv[0]);
            return false;
        }
    }
    if (!opt.bitrateExplicit) {
        opt.bitrate = (opt.mode == "balanced") ? 4000 : 12000;
    }
    if (opt.maxQp < 0) {
        opt.maxQp = (opt.mode == "balanced") ? 0 : 24;
    }
    return true;
}

MfEncoder::Config makeEncoderConfig(int w, int h, const Options& opt) {
    MfEncoder::Config cfg;
    cfg.width = w;
    cfg.height = h;
    cfg.fps = opt.fps;
    cfg.bitrateKbps = opt.bitrate;
    cfg.rateControl = (opt.mode == "balanced") ? MfEncoder::Config::RateControl::Cbr
                                                : MfEncoder::Config::RateControl::PeakVbr;
    cfg.maxQp = opt.maxQp;
    cfg.quality = (opt.mode == "balanced") ? 75 : 90;
    return cfg;
}

// Returns the NAL unit types found in an Annex-B byte stream.
std::vector<int> parseAnnexBNalTypes(const std::vector<uint8_t>& data) {
    std::vector<int> types;
    size_t i = 0;
    while (i + 3 <= data.size()) {
        size_t sc = std::string::npos;
        size_t scLen = 0;
        for (; i + 3 <= data.size(); ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (data[i + 2] == 1) {
                    sc = i;
                    scLen = 3;
                    break;
                }
                if (i + 4 <= data.size() && data[i + 2] == 0 && data[i + 3] == 1) {
                    sc = i;
                    scLen = 4;
                    break;
                }
            }
        }
        if (sc == std::string::npos) break;
        const size_t pos = sc + scLen;
        if (pos < data.size()) {
            types.push_back(data[pos] & 0x1F);
        }
        i = pos + 1;
    }
    return types;
}

int findSpsProfileIdc(const std::vector<uint8_t>& data) {
    size_t i = 0;
    while (i + 4 < data.size()) {
        size_t sc = std::string::npos;
        size_t scLen = 0;
        for (; i + 3 <= data.size(); ++i) {
            if (data[i] == 0 && data[i + 1] == 0) {
                if (i + 4 <= data.size() && data[i + 2] == 0 && data[i + 3] == 1) {
                    sc = i;
                    scLen = 4;
                    break;
                }
                if (data[i + 2] == 1) {
                    sc = i;
                    scLen = 3;
                    break;
                }
            }
        }
        if (sc == std::string::npos) break;
        const size_t pos = sc + scLen;
        if (pos >= data.size()) break;
        if ((data[pos] & 0x1F) == 7 && pos + 1 < data.size()) {
            return data[pos + 1];
        }
        i = pos + 1;
    }
    return -1;
}

static void normalizeCursorToRect(POINT pt, const RECT& rect, double& outX, double& outY,
                                  bool& outInside) {
    const long w = std::max<long>(1, rect.right - rect.left);
    const long h = std::max<long>(1, rect.bottom - rect.top);
    outInside = (pt.x >= rect.left && pt.x < rect.right && pt.y >= rect.top && pt.y < rect.bottom);
    outX = std::clamp(static_cast<double>(pt.x - rect.left) / static_cast<double>(w), 0.0, 1.0);
    outY = std::clamp(static_cast<double>(pt.y - rect.top) / static_cast<double>(h), 0.0, 1.0);
}

struct RtpTimestampClock {
    int64_t freq = 10000000;
    bool haveBase = false;
    int64_t baseQpc = 0;
    bool haveLast = false;
    uint64_t lastTs64 = 0;

    explicit RtpTimestampClock(int64_t qpcFrequency = 10000000)
        : freq(qpcFrequency > 0 ? qpcFrequency : 10000000) {}

    void reset() {
        haveBase = false;
        baseQpc = 0;
        haveLast = false;
        lastTs64 = 0;
    }

    uint32_t next(int64_t qpc) {
        if (!haveBase) {
            baseQpc = qpc;
            haveBase = true;
        }
        const int64_t delta = qpc >= baseQpc ? (qpc - baseQpc) : 0;
        const uint64_t uFreq = static_cast<uint64_t>(freq);
        const uint64_t uDelta = static_cast<uint64_t>(delta);
        // Split quotient/remainder so delta * 90000 never overflows uint64_t.
        const uint64_t secs = uDelta / uFreq;
        const uint64_t rem = uDelta % uFreq;
        uint64_t ts64 = secs * 90000ull + (rem * 90000ull) / uFreq;
        if (haveLast && ts64 <= lastTs64) {
            ts64 = lastTs64 + 1ull;
        }
        lastTs64 = ts64;
        haveLast = true;
        return static_cast<uint32_t>(ts64);
    }
};

int runSelfTest(const Options& opt) {
    std::printf("[self-test] CampusDesk host offline diagnostics (1.5s)\n");
    std::fflush(stdout);

    DxgiCapture capture;
    std::string err;

    const auto monitors = DxgiCapture::enumerateMonitors();
    std::printf("[self-test] active desktop outputs: %zu\n", monitors.size());
    for (size_t i = 0; i < monitors.size(); ++i) {
        const MonitorInfo& m = monitors[i];
        std::printf("[self-test] monitor[%zu]: adapter=\"%s\" device=\"%s\" rect=(%ld,%ld)-(%ld,%ld) %dx%d\n",
                    i, wideToUtf8(m.adapterName).c_str(), wideToUtf8(m.deviceName).c_str(),
                    static_cast<long>(m.rect.left), static_cast<long>(m.rect.top),
                    static_cast<long>(m.rect.right), static_cast<long>(m.rect.bottom), m.width,
                    m.height);
    }
    std::fflush(stdout);

    if (monitors.empty()) {
        std::printf("[self-test] FAIL: no active desktop outputs found\n");
        return 1;
    }
    if (opt.monitor < 0 || opt.monitor >= static_cast<int>(monitors.size())) {
        std::printf("[self-test] FAIL: monitor index %d out of range (0..%zu)\n", opt.monitor,
                    monitors.size() - 1);
        return 1;
    }

    if (!capture.init(opt.monitor, &err)) {
        std::printf("[self-test] FAIL: DXGI capture init failed: %s\n", err.c_str());
        return 1;
    }
    const MonitorInfo& mon = monitors[static_cast<size_t>(opt.monitor)];
    std::printf(
        "[self-test] capture: DXGI Desktop Duplication on monitor %d (adapter=\"%s\") logical=%dx%d "
        "rotation=%s raw_texture=%dx%d\n",
        opt.monitor, wideToUtf8(mon.adapterName).c_str(), capture.width(), capture.height(),
        DxgiCapture::rotationName(capture.rotation()), capture.sourceWidth(), capture.sourceHeight());

    // Print / validate UTF-8 host name serialization (e.g. Chinese --name).
    std::printf("[self-test] host name: \"%s\" hostId=%s\n", opt.hostName.c_str(),
                opt.hostId.c_str());
    {
        nlohmann::json probe;
        probe["type"] = "register";
        probe["role"] = "host";
        probe["hostId"] = opt.hostId;
        probe["hostName"] = opt.hostName;
        probe["screen"] = {{"width", capture.width()}, {"height", capture.height()}};
        std::printf("[self-test] register JSON (safe dump): %s\n", safeDump(probe).c_str());
    }
    std::fflush(stdout);

    MfEncoder encoder;
    MfEncoder::Config cfg = makeEncoderConfig(capture.width(), capture.height(), opt);
    if (!encoder.init(cfg, &err)) {
        std::printf("[self-test] FAIL: Media Foundation encoder init failed: %s\n", err.c_str());
        return 1;
    }
    std::printf(
        "[self-test] encoder: \"%s\" hardware=%s async=%s %dx%d @ %d fps, %d kbps mode=%s maxQp=%d\n",
        encoder.encoderName().c_str(), encoder.isHardware() ? "yes" : "no",
        encoder.isAsync() ? "yes" : "no", encoder.width(), encoder.height(), encoder.fps(),
        encoder.bitrateKbps(), opt.mode.c_str(), opt.maxQp);
    std::fflush(stdout);

    WinInput input;
    input.setMonitorRect(capture.monitorRect());

    struct KeyExpect {
        const char* code;
        uint16_t vk;
        uint16_t scan;
        bool extended;
    };
    const KeyExpect keyTests[] = {
        {"KeyA", 'A', 0x1E, false},         {"KeyZ", 'Z', 0x2C, false},
        {"Digit0", '0', 0x0B, false},       {"Digit9", '9', 0x0A, false},
        {"F1", VK_F1, 0x3B, false},         {"F12", VK_F12, 0x58, false},
        {"ShiftLeft", VK_LSHIFT, 0x2A, false},
        {"ShiftRight", VK_RSHIFT, 0x36, false},
        {"ControlLeft", VK_LCONTROL, 0x1D, false},
        {"ControlRight", VK_RCONTROL, 0x1D, true},
        {"AltLeft", VK_LMENU, 0x38, false}, {"AltRight", VK_RMENU, 0x38, true},
        {"MetaLeft", VK_LWIN, 0x5B, true},  {"MetaRight", VK_RWIN, 0x5C, true},
        {"Enter", VK_RETURN, 0x1C, false},  {"Escape", VK_ESCAPE, 0x01, false},
        {"Tab", VK_TAB, 0x0F, false},       {"Backspace", VK_BACK, 0x0E, false},
        {"Space", VK_SPACE, 0x39, false},   {"ArrowUp", VK_UP, 0x48, true},
        {"ArrowDown", VK_DOWN, 0x50, true}, {"ArrowLeft", VK_LEFT, 0x4B, true},
        {"ArrowRight", VK_RIGHT, 0x4D, true},
        {"PageUp", VK_PRIOR, 0x49, true},   {"PageDown", VK_NEXT, 0x51, true},
        {"Delete", VK_DELETE, 0x53, true},  {"Home", VK_HOME, 0x47, true},
        {"End", VK_END, 0x4F, true},        {"NumpadEnter", VK_RETURN, 0x1C, true},
        {"NumpadAdd", VK_ADD, 0x4E, false}, {"Semicolon", VK_OEM_1, 0x27, false},
        {"Slash", VK_OEM_2, 0x35, false},   {"ContextMenu", VK_APPS, 0x5D, true},
        {"PrintScreen", VK_SNAPSHOT, 0x37, true},
    };
    bool keymapOk = true;
    int keyPass = 0;
    const int keyTotal =
        static_cast<int>(sizeof(keyTests) / sizeof(keyTests[0]));
    for (const auto& k : keyTests) {
        uint16_t vk = 0;
        uint16_t scan = 0;
        bool ext = false;
        if (!WinInput::lookupKey(k.code, vk, scan, ext) || vk != k.vk || scan != k.scan ||
            ext != k.extended) {
            std::printf("[self-test] keymap FAIL: %s -> vk=0x%02X scan=0x%02X ext=%d (expected vk=0x%02X scan=0x%02X ext=%d)\n",
                        k.code, vk, scan, ext ? 1 : 0, k.vk, k.scan, k.extended ? 1 : 0);
            keymapOk = false;
        } else {
            ++keyPass;
        }
    }
    {
        uint16_t vk = 0, scan = 0;
        bool ext = false;
        if (WinInput::lookupKey("NotARealKey", vk, scan, ext)) {
            std::printf("[self-test] keymap FAIL: unknown key unexpectedly mapped\n");
            keymapOk = false;
        }
    }
    std::printf("[self-test] keymap: %d/%d W3C code lookups OK%s\n", keyPass, keyTotal,
                keymapOk ? "" : " (with failures)");

    auto start = Clock::now();
    std::vector<uint8_t> cached;
    int cachedW = 0;
    int cachedH = 0;
    int cachedStride = 0;
    uint64_t capturedFrames = 0;
    uint64_t encodedFrames = 0;
    uint64_t encodeTimeCount = 0;
    double encodeTimeSumMs = 0.0;
    uint64_t keyframeCount = 0;
    uint64_t totalBytes = 0;
    bool annexBValid = true;
    bool allKeyframesValid = true;
    bool allNonKeyframesValid = true;
    bool nalsFiltered = true;
    bool firstKeyframeValid = false;
    bool firstKeyframeSeen = false;
    std::vector<int> firstKeyframeTypes;
    std::string firstKeyframeInfo;
    auto formatNalTypes = [](const std::vector<int>& types) {
        std::string s = "[";
        for (size_t i = 0; i < types.size(); ++i) {
            if (i) s += ",";
            s += std::to_string(types[i]);
        }
        s += "]";
        return s;
    };
    auto keyframeLayoutOk = [](const std::vector<int>& types) {
        if (types.size() < 3 || types[0] != 7 || types[1] != 8) return false;
        bool hasIdr = false;
        for (size_t i = 2; i < types.size(); ++i) {
            if (types[i] == 5) {
                hasIdr = true;
            } else if (types[i] != 1) {
                return false;
            }
        }
        return hasIdr;
    };
    bool forcedKeyframeTested = false;
    bool forcedKeyframeValid = false;
    bool attemptForced = false;
    bool initialKeyframeRequested = false;
    bool fatalError = false;
    int spsProfileIdc = -1;
    uint64_t lastNonBlackPixels = 0;
    uint64_t lastTotalPixels = 0;
    double lastMeanBrightness = 0.0;
    bool haveFrameStats = false;
    auto lastEncode = start;
    bool haveLastEncode = false;
    const auto frameInterval = std::chrono::microseconds(1000000 / std::max(1, opt.fps));
    const uint16_t kSelfTestMaxH264FragmentSize = 1150;
    auto rtpCfg = std::make_shared<rtc::RtpPacketizationConfig>(0x12345678u, "self-test",
                                                               static_cast<uint8_t>(96), 90000u);
    auto rtpPacketizer = std::make_shared<rtc::H264RtpPacketizer>(
        rtc::NalUnit::Separator::StartSequence, rtpCfg, kSelfTestMaxH264FragmentSize);
    size_t maxRtpBytes = 0;
    auto packetizeAndTrack = [&](const std::vector<uint8_t>& annexB) {
        if (annexB.empty()) return;
        rtc::message_vector msgs;
        rtc::binary payload(reinterpret_cast<const std::byte*>(annexB.data()),
                            reinterpret_cast<const std::byte*>(annexB.data()) + annexB.size());
        msgs.push_back(rtc::make_message(std::move(payload)));
        rtpPacketizer->outgoing(msgs, [](rtc::message_ptr) {});
        for (const auto& m : msgs) {
            if (m && m->size() > maxRtpBytes) maxRtpBytes = m->size();
        }
    };

    while (Clock::now() - start < std::chrono::milliseconds(1500)) {
        const auto now = Clock::now();
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        FrameView view{};
        CaptureResult res = capture.acquireFrame(16, view, &err);
        if (res == CaptureResult::Error) {
            std::printf("[self-test] FAIL: capture error: %s\n", err.c_str());
            fatalError = true;
            break;
        }
        if (res == CaptureResult::AccessLost) {
            std::printf("[self-test] capture: %s\n", err.c_str());
            continue;
        }

        if (res == CaptureResult::Frame) {
            ++capturedFrames;
            {
                const uint64_t totalPixels =
                    static_cast<uint64_t>(view.width) * static_cast<uint64_t>(view.height);
                uint64_t nonBlack = 0;
                uint64_t brightnessSum = 0;
                for (int y = 0; y < view.height; ++y) {
                    const uint8_t* row =
                        view.data + static_cast<size_t>(y) * static_cast<size_t>(view.stride);
                    for (int x = 0; x < view.width; ++x) {
                        const uint8_t b = row[0];
                        const uint8_t g = row[1];
                        const uint8_t r = row[2];
                        if ((b | g | r) != 0) ++nonBlack;
                        brightnessSum += static_cast<uint64_t>(r + g + b);
                        row += 4;
                    }
                }
                lastNonBlackPixels = nonBlack;
                lastTotalPixels = totalPixels;
                lastMeanBrightness =
                    totalPixels > 0
                        ? static_cast<double>(brightnessSum) / (3.0 * static_cast<double>(totalPixels))
                        : 0.0;
                haveFrameStats = true;
            }
            cachedW = view.width;
            cachedH = view.height;
            cachedStride = cachedW * 4;
            cached.resize(static_cast<size_t>(cachedW) * static_cast<size_t>(cachedH) * 4);
            for (int y = 0; y < cachedH; ++y) {
                std::memcpy(cached.data() + static_cast<size_t>(y) * static_cast<size_t>(cachedStride),
                            view.data + static_cast<size_t>(y) * static_cast<size_t>(view.stride),
                            static_cast<size_t>(cachedStride));
            }
        } else {
            if (cached.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            if (haveLastEncode && Clock::now() - lastEncode < std::chrono::milliseconds(30)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
        }

        if (cached.empty()) {
            continue;
        }

        bool force = false;
        if (!initialKeyframeRequested) {
            force = true;
            initialKeyframeRequested = true;
        }
        if (!forcedKeyframeTested && encodedFrames >= 1 && elapsedMs >= 750) {
            force = true;
            forcedKeyframeTested = true;
            attemptForced = true;
        }

        EncodedFrame out;
        std::string encErr;
        const auto encodeStart = Clock::now();
        if (!encoder.encode(cached.data(), cachedW, cachedH, cachedStride, force, out, &encErr)) {
            std::printf("[self-test] FAIL: encode error: %s\n", encErr.c_str());
            fatalError = true;
            break;
        }
        encodeTimeSumMs +=
            std::chrono::duration<double, std::milli>(Clock::now() - encodeStart).count();
        ++encodeTimeCount;
        lastEncode = Clock::now();
        haveLastEncode = true;
        if (out.data.empty()) {
            continue;
        }

        ++encodedFrames;
        totalBytes += out.data.size();

        const auto nalTypes = parseAnnexBNalTypes(out.data);
        bool hasSps = false;
        bool hasPps = false;
        bool hasIdr = false;
        for (int t : nalTypes) {
            if (t == 7) hasSps = true;
            if (t == 8) hasPps = true;
            if (t == 5) hasIdr = true;
        }
        const bool starts4Byte = out.data.size() >= 4 && out.data[0] == 0 && out.data[1] == 0 &&
                                 out.data[2] == 0 && out.data[3] == 1;
        if (!starts4Byte) annexBValid = false;
        bool hasForbiddenNal = false;
        for (int t : nalTypes) {
            if (t == 9 || t == 6 || t == 12) hasForbiddenNal = true;
        }
        if (hasForbiddenNal) nalsFiltered = false;

        if (out.keyframe) {
            ++keyframeCount;
            packetizeAndTrack(out.data);
            if (spsProfileIdc < 0) {
                const int idc = findSpsProfileIdc(out.data);
                if (idc >= 0) spsProfileIdc = idc;
            }
            const bool layoutOk = keyframeLayoutOk(nalTypes) && hasSps && hasPps && hasIdr &&
                                  !hasForbiddenNal;
            if (!starts4Byte || !layoutOk) {
                allKeyframesValid = false;
                std::printf(
                    "[self-test] keyframe validation FAIL: bytes=%zu nals=%zu types=%s forbidden=%d sps=%d pps=%d idr=%d\n",
                    out.data.size(), nalTypes.size(), formatNalTypes(nalTypes).c_str(),
                    hasForbiddenNal ? 1 : 0, hasSps ? 1 : 0, hasPps ? 1 : 0, hasIdr ? 1 : 0);
            }
            if (!firstKeyframeSeen) {
                firstKeyframeSeen = true;
                firstKeyframeValid = starts4Byte && layoutOk;
                firstKeyframeTypes = nalTypes;
                char info[256];
                std::snprintf(info, sizeof(info),
                              "bytes=%zu nals=%zu types=%s SPS=%d PPS=%d IDR=%d",
                              out.data.size(), nalTypes.size(), formatNalTypes(nalTypes).c_str(),
                              hasSps ? 1 : 0, hasPps ? 1 : 0, hasIdr ? 1 : 0);
                firstKeyframeInfo = info;
            }
            if (attemptForced) {
                forcedKeyframeValid = starts4Byte && layoutOk;
                attemptForced = false;
            }
        } else {
            bool ok = !nalTypes.empty() && starts4Byte;
            for (int t : nalTypes) {
                if (t != 1) ok = false;
            }
            if (!ok && allNonKeyframesValid) {
                std::printf(
                    "[self-test] non-keyframe validation FAIL: bytes=%zu nals=%zu types=%s\n",
                    out.data.size(), nalTypes.size(), formatNalTypes(nalTypes).c_str());
            }
            if (!ok) allNonKeyframesValid = false;
        }
    }

    const int elapsedMs =
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
    const double kbps = elapsedMs > 0
                            ? static_cast<double>(totalBytes) * 8.0 / 1000.0 /
                                  (static_cast<double>(elapsedMs) / 1000.0)
                            : 0.0;
    const double avgEncodeMs =
        encodeTimeCount > 0 ? encodeTimeSumMs / static_cast<double>(encodeTimeCount) : 0.0;
    std::printf(
        "[self-test] frames: captured=%llu encoded=%llu keyframes=%llu bytes=%llu avg=%.0f kbps avg_encode=%.2f ms in %d ms\n",
        static_cast<unsigned long long>(capturedFrames),
        static_cast<unsigned long long>(encodedFrames),
        static_cast<unsigned long long>(keyframeCount),
        static_cast<unsigned long long>(totalBytes), kbps, avgEncodeMs, elapsedMs);
    std::printf("[self-test] Annex-B start codes: %s\n", annexBValid ? "OK" : "FAIL");
    std::printf("[self-test] keyframe NAL types: %s\n",
                firstKeyframeTypes.empty() ? "[]" : formatNalTypes(firstKeyframeTypes).c_str());
    std::printf("[self-test] NAL filter (no AUD(9)/SEI(6)/Filler(12)): %s\n",
                nalsFiltered && allKeyframesValid && allNonKeyframesValid ? "OK" : "FAIL");
    std::printf("[self-test] keyframe SPS/PPS/IDR: %s%s%s\n",
                allKeyframesValid && firstKeyframeValid ? "OK" : "FAIL",
                firstKeyframeInfo.empty() ? "" : " - ", firstKeyframeInfo.c_str());
    std::printf("[self-test] SPS profile_idc=0x%02X (%s): %s\n", spsProfileIdc & 0xFF,
                spsProfileIdc == 0x42 ? "Baseline" : (spsProfileIdc == 0x4D ? "Main" : "Other"),
                spsProfileIdc == 0x42 ? "OK" : "FAIL");
    if (haveFrameStats) {
        const double pct = lastTotalPixels > 0
                               ? 100.0 * static_cast<double>(lastNonBlackPixels) /
                                     static_cast<double>(lastTotalPixels)
                               : 0.0;
    std::printf(
        "[self-test] captured frame pixels: non-black=%llu/%llu (%.1f%%) mean_brightness=%.2f\n",
        static_cast<unsigned long long>(lastNonBlackPixels),
        static_cast<unsigned long long>(lastTotalPixels), pct, lastMeanBrightness);
    std::printf(
        "[self-test] capture geometry: logical=%dx%d rotation=%s raw_texture=%dx%d\n",
        capture.width(), capture.height(), DxgiCapture::rotationName(capture.rotation()),
        capture.sourceWidth(), capture.sourceHeight());
    }
    if (forcedKeyframeTested) {
        std::printf("[self-test] forced keyframe (CODECAPI_AVEncVideoForceKeyFrame): %s\n",
                    forcedKeyframeValid ? "OK" : "FAIL");
    }

    {
        std::vector<uint8_t> syntheticIdr(130000, 0xAB);
        syntheticIdr[0] = 0x00;
        syntheticIdr[1] = 0x00;
        syntheticIdr[2] = 0x00;
        syntheticIdr[3] = 0x01;
        syntheticIdr[4] = 0x65;
        packetizeAndTrack(syntheticIdr);
    }
    const size_t maxIpv6SrtpBytes = maxRtpBytes + 10 + 8 + 40;
    const bool mtuOk = (maxRtpBytes > 0 && maxIpv6SrtpBytes <= 1280);
    std::printf("[self-test] RTP MTU guard (IPv6+SRTP <= 1280): %s (max_rtp=%zu max_ipv6_srtp=%zu)\n",
                mtuOk ? "OK" : "FAIL", maxRtpBytes, maxIpv6SrtpBytes);

    bool cursorTelemetryOk = true;
    {
        double nx = 0.0, ny = 0.0;
        bool inside = false;
        const RECT normalRect{0, 0, 1920, 1080};
        normalizeCursorToRect(POINT{960, 540}, normalRect, nx, ny, inside);
        if (std::fabs(nx - 0.5) > 1e-6 || std::fabs(ny - 0.5) > 1e-6 || !inside) {
            cursorTelemetryOk = false;
        }
        const RECT rotatedRect{-1080, -440, 0, 1480};
        normalizeCursorToRect(POINT{-540, 520}, rotatedRect, nx, ny, inside);
        if (std::fabs(nx - 0.5) > 1e-6 || std::fabs(ny - 0.5) > 1e-6 || !inside) {
            cursorTelemetryOk = false;
        }
        normalizeCursorToRect(POINT{100, 100}, rotatedRect, nx, ny, inside);
        if (std::fabs(nx - 1.0) > 1e-6 || std::fabs(ny - 0.28125) > 1e-4 || inside) {
            cursorTelemetryOk = false;
        }
    }
    std::printf("[self-test] cursor telemetry normalize: %s\n",
                cursorTelemetryOk ? "OK" : "FAIL");

    bool rtpClockOk = true;
    {
        RtpTimestampClock clk(10000000);
        const int64_t freq = 10000000;
        const int64_t qpc0 = 1000000;
        const uint32_t t0 = clk.next(qpc0);
        if (t0 != 0) rtpClockOk = false;
        const uint32_t t1 = clk.next(qpc0 + 166667);
        const uint32_t dt1 = t1 - t0;
        if (dt1 < 1490 || dt1 > 1510) rtpClockOk = false;
        const int64_t sameQpc = qpc0 + 166667;
        const uint32_t tSame = clk.next(sameQpc);
        if (tSame != t1 + 1) rtpClockOk = false;

        const int64_t qpc8h = sameQpc + 30600 * freq;
        const uint32_t tAfter8h = clk.next(qpc8h);
        const uint32_t tAfter8hNext = clk.next(qpc8h + 333333);
        const uint32_t dt8h = tAfter8hNext - tAfter8h;
        if (dt8h < 2990 || dt8h > 3010) rtpClockOk = false;

        const int64_t qpc24h = qpc8h + 86400 * freq;
        const uint32_t tAfter24h = clk.next(qpc24h);
        const uint32_t tAfter24hNext = clk.next(qpc24h + 333333);
        const uint32_t dt24h = tAfter24hNext - tAfter24h;
        if (dt24h < 2990 || dt24h > 3010) rtpClockOk = false;

        clk.reset();
        if (clk.next(qpc24h + 500000) != 0) rtpClockOk = false;
    }
    std::printf("[self-test] RTP timestamp 64-bit clock (overnight wrap): %s\n",
                rtpClockOk ? "OK" : "FAIL");

    std::string ftErr;
    const bool ftOk = FileTransferManager::runSelfTest(&ftErr);
    std::printf("[self-test] file transfer guard (sanitize/dedup): %s%s%s\n",
                ftOk ? "OK" : "FAIL", (!ftOk && !ftErr.empty()) ? " - " : "",
                (!ftOk && !ftErr.empty()) ? ftErr.c_str() : "");

    std::string clipImgErr;
    const bool clipImgOk = WinInput::runClipboardImageSelfTest(&clipImgErr);
    std::printf("[self-test] clipboard image WIC decode: %s%s%s\n", clipImgOk ? "OK" : "FAIL",
                (!clipImgOk && !clipImgErr.empty()) ? " - " : "",
                (!clipImgOk && !clipImgErr.empty()) ? clipImgErr.c_str() : "");

    bool iceServerParseOk = true;
    {
        const auto mixed = nlohmann::json::parse(R"([
            "stun:stun.example.com:3478",
            {"urls": "stun:stun2.example.com:3478"},
            {"urls": ["turn:turn.example.com:3478?transport=udp", "turns:turn.example.com:5349?transport=tcp"],
             "username": "1798710000:h-xu",
             "credential": "Ab+c/d=="}
        ])");
        const auto parsed = parseIceServersJson(mixed);
        if (parsed.size() != 4) iceServerParseOk = false;
        if (iceServerParseOk) {
            if (parsed[0].url != "stun:stun.example.com:3478" || !parsed[0].username.empty() ||
                !parsed[0].credential.empty()) {
                iceServerParseOk = false;
            }
            if (parsed[1].url != "stun:stun2.example.com:3478" || !parsed[1].username.empty() ||
                !parsed[1].credential.empty()) {
                iceServerParseOk = false;
            }
            if (parsed[2].url != "turn:turn.example.com:3478?transport=udp" ||
                parsed[2].username != "1798710000:h-xu" ||
                parsed[2].credential != "Ab+c/d==") {
                iceServerParseOk = false;
            }
            if (parsed[3].url != "turns:turn.example.com:5349?transport=tcp" ||
                parsed[3].username != "1798710000:h-xu" ||
                parsed[3].credential != "Ab+c/d==") {
                iceServerParseOk = false;
            }
        }
        std::printf("[self-test] ICE server parse (STUN+TURN auth): %s\n",
                    iceServerParseOk ? "OK" : "FAIL");
    }

    const bool profileValid = (spsProfileIdc == 0x42);
    const bool pixelsValid = haveFrameStats && lastNonBlackPixels > 0;
    const bool pass = !fatalError && capturedFrames >= 1 && encodedFrames >= 1 &&
                      keyframeCount >= 1 && annexBValid && allKeyframesValid &&
                      allNonKeyframesValid && nalsFiltered && firstKeyframeValid && keymapOk &&
                      profileValid && pixelsValid && mtuOk && ftOk && clipImgOk &&
                      cursorTelemetryOk && rtpClockOk && iceServerParseOk;
    std::printf("[self-test] %s\n", pass ? "PASSED" : "FAILED");
    std::fflush(stdout);

    encoder.shutdown();
    capture.shutdown();
    return pass ? 0 : 1;
}

std::vector<MonitorMeta> buildMonitorMetas() {
    const auto infos = DxgiCapture::enumerateMonitors();
    std::vector<MonitorMeta> result;
    result.reserve(infos.size());
    bool anyPrimary = false;
    for (size_t i = 0; i < infos.size(); ++i) {
        const MonitorInfo& m = infos[i];
        const bool primary = m.rect.left <= 0 && 0 < m.rect.right && m.rect.top <= 0 &&
                             0 < m.rect.bottom;
        if (primary) anyPrimary = true;
        result.push_back({static_cast<int>(i), m.width, m.height, primary});
    }
    if (!anyPrimary && !result.empty()) result[0].primary = true;
    return result;
}

struct WsEvent {
    enum class Type { Open, Closed, Error, Message };
    Type type;
    std::string data;
    uint64_t gen = 0;
};

} // namespace

// Raises the Windows timer resolution to 1ms for the lifetime of the process so
// libdatachannel's ThreadPool and the frame pacing loop wake on time.
struct TimerResolutionGuard {
    bool active = false;
    TimerResolutionGuard() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
    ~TimerResolutionGuard() {
        if (active) timeEndPeriod(1);
    }
    TimerResolutionGuard(const TimerResolutionGuard&) = delete;
    TimerResolutionGuard& operator=(const TimerResolutionGuard&) = delete;
};

struct SingletonMutexGuard {
    HANDLE handle = nullptr;
    SingletonMutexGuard() = default;
    ~SingletonMutexGuard() {
        if (handle) CloseHandle(handle);
    }
    SingletonMutexGuard(const SingletonMutexGuard&) = delete;
    SingletonMutexGuard& operator=(const SingletonMutexGuard&) = delete;
};

int main(int argc, char** argv) {
    TimerResolutionGuard timerGuard;
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    std::vector<std::string> utf8Args;
    getUtf8Args(argc, argv, utf8Args);
    std::vector<char*> utf8Argv;
    utf8Argv.reserve(utf8Args.size() + 1);
    for (auto& a : utf8Args) utf8Argv.push_back(a.data());
    utf8Argv.push_back(nullptr);

    Options opt;
    if (!parseArgs(static_cast<int>(utf8Args.size()), utf8Argv.data(), opt)) {
        return 2;
    }
    if (opt.selfTest) {
        opt.notify = false;
        opt.enableTray = false;
    }

    SingletonMutexGuard singletonGuard;
    if (!opt.selfTest && opt.enableTray && !opt.allowMultiple) {
        singletonGuard.handle = CreateMutexW(nullptr, FALSE, L"Local\\CampusDeskHostSingleton");
        if (singletonGuard.handle && GetLastError() == ERROR_ALREADY_EXISTS) {
            std::fprintf(stderr,
                         "[host] Another CampusDesk Host is already running (check the system tray "
                         "icon, or run scripts\\stop_campusdesk.ps1). Pass --allow-multiple to "
                         "override.\n");
            std::fflush(stderr);
            return 2;
        }
    }

    if (opt.verbose) {
        rtc::InitLogger(rtc::LogLevel::Verbose);
    }

    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool coInit = SUCCEEDED(coHr);
    const bool coInitChangedMode = (coHr == RPC_E_CHANGED_MODE);
    (void)coInitChangedMode;

    SetConsoleCtrlHandler(ctrlHandler, TRUE);

    int exitCode = 0;
    if (opt.selfTest) {
        exitCode = runSelfTest(opt);
        if (coInit) CoUninitialize();
        return exitCode;
    }

    const std::filesystem::path resolvedTransferDir =
        opt.transferDir.empty()
            ? FileTransferManager::defaultTransferDir()
            : std::filesystem::path(utf8ToWide(opt.transferDir));
    const std::string transferDirUtf8 = wideToUtf8(resolvedTransferDir.wstring());

    TrayIcon trayIcon;
    std::atomic<bool> disconnectAllRequested{false};

    diagOpen("logs/host_diag.log");
    diagWriteLine("START hostId=%s name=\"%s\" server=%s fps=%d bitrate=%d monitor=%d maxClients=%d notify=%d",
                  opt.hostId.c_str(), opt.hostName.c_str(), opt.server.c_str(), opt.fps,
                  opt.bitrate, opt.monitor, opt.maxClients, opt.notify ? 1 : 0);
    logLine("file transfer dir: %s (max file %d MB)", transferDirUtf8.c_str(), opt.maxFileMb);

    // Shared state used across main thread and libdatachannel callback threads.
    std::mutex wsEventMutex;
    std::deque<WsEvent> wsEvents;
    std::mutex signalMutex;
    std::deque<std::string> signalQueue;
    std::atomic<bool> keyframeNeeded{false};
    // Main-thread owned: last keyframe emission time, gating forced keyframes
    // (PLI/kf) to at most one per 1000ms to avoid IDR bursts choking decoders.
    Clock::time_point lastKeyframeSentAt{};
    // Main-thread owned: last emitted video frame time, driving 2 fps idle
    // keepalive P-frames so Chromium's 3s no-frame PLI watchdog & jitter buffer
    // never blow up while the desktop is static.
    Clock::time_point lastVideoSentAt{};
    std::mutex resyncMutex;
    bool resyncPending = false;
    Clock::time_point resyncAt{};
    std::mutex encoderInfoMutex;
    std::string encoderLabel;
    std::atomic<int> statFps{0};
    std::atomic<int> statKbps{0};

    auto queueSignal = [&](const nlohmann::json& j) {
        std::lock_guard<std::mutex> lock(signalMutex);
        signalQueue.push_back(safeDump(j));
    };

    // Capture / encoder / input are declared before sessions so sessions are
    // destroyed first (callback lambdas reference input).
    DxgiCapture capture;
    std::string capErr;
    if (!capture.init(opt.monitor, &capErr)) {
        logLine("DXGI capture init failed: %s", capErr.c_str());
        diagWriteLine("capture init failed: %s", capErr.c_str());
        diagClose();
        if (coInit) CoUninitialize();
        return 1;
    }
    logLine("capture ready: monitor %d logical=%dx%d rotation=%s raw=%dx%d", opt.monitor,
            capture.width(), capture.height(), DxgiCapture::rotationName(capture.rotation()),
            capture.sourceWidth(), capture.sourceHeight());
    diagWriteLine("capture ready: monitor=%d logical=%dx%d rotation=%s raw=%dx%d", opt.monitor,
                  capture.width(), capture.height(),
                  DxgiCapture::rotationName(capture.rotation()), capture.sourceWidth(),
                  capture.sourceHeight());

    MfEncoder encoder;
    MfEncoder::Config encCfg = makeEncoderConfig(capture.width(), capture.height(), opt);
    if (!encoder.init(encCfg, &capErr)) {
        logLine("Media Foundation encoder init failed: %s", capErr.c_str());
        diagWriteLine("encoder init failed: %s", capErr.c_str());
        diagClose();
        capture.shutdown();
        if (coInit) CoUninitialize();
        return 1;
    }
    {
        std::lock_guard<std::mutex> lock(encoderInfoMutex);
        encoderLabel = encoder.encoderName();
    }
    logLine("encoder ready: %s hardware=%s async=%s %dx%d @ %d fps %d kbps mode=%s maxQp=%d",
            encoder.encoderName().c_str(), encoder.isHardware() ? "yes" : "no",
            encoder.isAsync() ? "yes" : "no", encoder.width(), encoder.height(), encoder.fps(),
            encoder.bitrateKbps(), opt.mode.c_str(), opt.maxQp);
    diagWriteLine("encoder ready: %s hardware=%s async=%s %dx%d @ %d fps %d kbps mode=%s maxQp=%d",
                  encoder.encoderName().c_str(), encoder.isHardware() ? "yes" : "no",
                  encoder.isAsync() ? "yes" : "no", encoder.width(), encoder.height(),
                  encoder.fps(), encoder.bitrateKbps(), opt.mode.c_str(), opt.maxQp);

    WinInput input;
    input.setMonitorRect(capture.monitorRect());

    LARGE_INTEGER qpcFreq{};
    QueryPerformanceFrequency(&qpcFreq);
    if (qpcFreq.QuadPart <= 0) qpcFreq.QuadPart = 1;

    std::map<std::string, std::shared_ptr<RtcSession>> sessions;
    std::unordered_map<std::string, std::shared_ptr<FileTransferManager>> fileManagers;
    std::unordered_map<std::string, std::string> clientIps;
    std::unordered_map<std::string, bool> connectedNotified;
    std::unordered_map<std::string, bool> cursorInitialSent;
    int activeMonitor = opt.monitor;
    std::atomic<int> requestedMonitor{-1};

    auto refreshTrayStatus = [&]() {
        if (!trayIcon.isRunning()) return;
        int activeCount = 0;
        std::string summary;
        for (const auto& kv : sessions) {
            if (!kv.second || kv.second->isClosed()) continue;
            ++activeCount;
            auto ipIt = clientIps.find(kv.first);
            const std::string& label =
                (ipIt != clientIps.end() && !ipIt->second.empty()) ? ipIt->second : kv.first;
            if (!summary.empty()) summary += ", ";
            summary += label;
        }
        trayIcon.updateStatus(activeCount, opt.maxClients, summary);
    };

    auto notifyUser = [&](const std::wstring& title, const std::wstring& body, bool warning) {
        if (!opt.notify) return;
        if (trayIcon.isRunning()) {
            trayIcon.showNotification(title, body, warning);
            return;
        }
        showDesktopNotification(title, body, warning);
    };

    if (opt.enableTray) {
        TrayIcon::Callbacks trayCb;
        trayCb.onOpenTransferDir = [&resolvedTransferDir]() {
            std::error_code ec;
            std::filesystem::create_directories(resolvedTransferDir, ec);
            ShellExecuteW(nullptr, L"open", resolvedTransferDir.c_str(), nullptr, nullptr,
                          SW_SHOWNORMAL);
        };
        trayCb.onDisconnectAll = [&disconnectAllRequested]() {
            disconnectAllRequested.store(true);
        };
        trayCb.onExitRequested = []() { g_running.store(false); };
        if (trayIcon.start(opt.maxClients, std::move(trayCb))) {
            logLine("tray icon ready (maxClients=%d)", opt.maxClients);
            refreshTrayStatus();
        } else {
            logLine("tray icon failed to start; continuing without persistent tray");
        }
    }

    auto removeFileManager = [&](const std::string& clientId) {
        auto ftIt = fileManagers.find(clientId);
        if (ftIt == fileManagers.end()) return;
        if (ftIt->second) {
            try {
                ftIt->second->shutdown();
            } catch (...) {
            }
        }
        fileManagers.erase(ftIt);
    };

    // Builds callbacks for a new client session. ftSlot is populated with the
    // session's FileTransferManager right after the session is constructed.
    auto buildCallbacks = [&](const std::string& clientId,
                              std::shared_ptr<std::weak_ptr<FileTransferManager>> ftSlot) {
        RtcSession::Callbacks cb;
        cb.onLocalOffer = [clientId, &queueSignal](const std::string& sdp) {
            nlohmann::json j;
            j["type"] = "offer";
            j["targetId"] = clientId;
            j["sdp"] = sdp;
            queueSignal(j);
        };
        cb.onLocalCandidate = [clientId, &queueSignal](const std::string& candidate,
                                                       const std::string& mid) {
            if (candidate.empty()) return;
            nlohmann::json j;
            j["type"] = "ice";
            j["targetId"] = clientId;
            j["candidate"] = candidate;
            j["mid"] = mid;
            queueSignal(j);
        };
        cb.onVideoOpen = [clientId, &keyframeNeeded]() {
            keyframeNeeded.store(true);
            logLine("client %s video track open", clientId.c_str());
        };
        cb.onVideoClosed = [clientId]() {
            logLine("client %s video track closed", clientId.c_str());
        };
        cb.onKeyframeRequest = [&keyframeNeeded]() { keyframeNeeded.store(true); };

        cb.onMouseMove = [&input](double x, double y) { input.moveAbsolute(x, y); };
        cb.onMouseRelative = [&input](int dx, int dy) { input.moveRelative(dx, dy); };
        cb.onMouseButton = [&input](int button, bool down, std::optional<double> x,
                                    std::optional<double> y) {
            input.mouseButton(button, down, x, y);
        };
        cb.onMouseWheel = [&input](int dx, int dy) { input.mouseWheel(dx, dy); };
        cb.onKey = [&input](const std::string& code, int vk, bool down) {
            input.keyEvent(code, vk, down);
        };
        cb.onText = [&input](const std::string& text) { input.injectUnicodeText(text); };
        cb.onReset = [&input]() { input.releaseAll(); };
        cb.onClipboard = [&input](const std::string& text) { input.setClipboardText(text); };
        cb.onPing = [&encoderInfoMutex, &encoderLabel, &statFps, &statKbps](uint64_t ts) -> std::string {
            std::string label;
            {
                std::lock_guard<std::mutex> lk(encoderInfoMutex);
                label = encoderLabel;
            }
            nlohmann::json j;
            j["t"] = "pong";
            j["ts"] = ts;
            j["fps"] = statFps.load();
            j["kbps"] = statKbps.load();
            j["encoder"] = label;
            return safeDump(j);
        };
        cb.onSwitchMonitor = [&requestedMonitor](int monitorId) {
            requestedMonitor.store(monitorId);
        };
        cb.onDiag = [](const std::string& line) { diagWriteLine("%s", line.c_str()); };
        cb.onFileOpen = [clientId]() {
            logLine("client %s file channel open", clientId.c_str());
        };
        cb.onFileClosed = [clientId, ftSlot]() {
            logLine("client %s file channel closed", clientId.c_str());
            auto ft = ftSlot ? ftSlot->lock() : nullptr;
            if (ft) ft->handleChannelClosed();
        };
        cb.onFileText = [ftSlot](const std::string& text) {
            auto ft = ftSlot ? ftSlot->lock() : nullptr;
            if (ft) ft->handleTextMessage(text);
        };
        cb.onFileBinary = [ftSlot](const uint8_t* data, size_t size) {
            auto ft = ftSlot ? ftSlot->lock() : nullptr;
            if (ft) ft->handleBinaryMessage(data, size);
        };
        return cb;
    };

    // WebSocket signaling state (main thread owned).
    std::shared_ptr<rtc::WebSocket> ws;
    bool wsOpen = false;
    bool wsConnecting = false;
    uint64_t wsGen = 0;
    Clock::time_point nextWsAttempt = Clock::now();
    std::vector<IceServerConfig> serverIceServers;

    auto effectiveIceServers =
        [&](const std::vector<IceServerConfig>* overrideServerIce = nullptr) {
            const std::vector<IceServerConfig>& serverIce =
                (overrideServerIce && !overrideServerIce->empty()) ? *overrideServerIce
                                                                   : serverIceServers;
            std::vector<IceServerConfig> merged;
            merged.reserve(opt.stun.size() + serverIce.size());
            auto addUnique = [&merged](const IceServerConfig& entry) {
                if (entry.url.empty()) return;
                for (const auto& existing : merged) {
                    if (existing.url == entry.url && existing.username == entry.username) {
                        return;
                    }
                }
                merged.push_back(entry);
            };
            for (const auto& url : opt.stun) addUnique(IceServerConfig{url, "", ""});
            for (const auto& entry : serverIce) addUnique(entry);
            return merged;
        };

    auto closeAllSessions = [&]() {
        for (auto& kv : fileManagers) {
            if (kv.second) {
                try {
                    kv.second->shutdown();
                } catch (...) {
                }
            }
        }
        fileManagers.clear();
        if (sessions.empty()) return;
        for (auto& kv : sessions) {
            logLine("closing session %s", kv.first.c_str());
            kv.second->close();
        }
        sessions.clear();
        clientIps.clear();
        connectedNotified.clear();
        cursorInitialSent.clear();
        input.releaseAll();
    };

    auto notifyDisconnected = [&](const std::string& clientId, const std::string& ip) {
        auto nit = connectedNotified.find(clientId);
        if (nit == connectedNotified.end()) return;
        connectedNotified.erase(nit);
        if (!opt.notify) return;
        const std::string label = ip.empty() ? clientId : ip;
        const std::wstring body = L"来源: " + utf8ToWide(label) + L"  当前在线: " +
                                  std::to_wstring(sessions.size()) + L"/" +
                                  std::to_wstring(opt.maxClients);
        notifyUser(L"CampusDesk — 远控设备已断开", body, false);
    };

    auto purgeClosedSessions = [&]() {
        std::vector<std::pair<std::string, std::string>> closedClients;
        for (auto it = sessions.begin(); it != sessions.end();) {
            if (it->second->isClosed()) {
                logLine("client %s session closed", it->first.c_str());
                it->second->close();
                removeFileManager(it->first);
                cursorInitialSent.erase(it->first);
                auto ipIt = clientIps.find(it->first);
                closedClients.emplace_back(it->first,
                                           ipIt != clientIps.end() ? ipIt->second : std::string());
                clientIps.erase(it->first);
                it = sessions.erase(it);
                input.releaseAll();
            } else {
                ++it;
            }
        }
        for (const auto& c : closedClients) {
            notifyDisconnected(c.first, c.second);
        }
        if (!closedClients.empty()) {
            refreshTrayStatus();
        }
    };

    auto sendSignalRaw = [&](const std::string& message) -> bool {
        if (!ws || !wsOpen) return false;
        try {
            if (!ws->send(message)) {
                logLine("WebSocket send failed (%zu bytes)", message.size());
                return false;
            }
            return true;
        } catch (const std::exception& e) {
            logLine("WebSocket send exception: %s", e.what());
        } catch (...) {
            logLine("WebSocket send exception");
        }
        return false;
    };

    auto flushSignals = [&]() {
        std::deque<std::string> msgs;
        {
            std::lock_guard<std::mutex> lk(signalMutex);
            msgs.swap(signalQueue);
        }
        if (msgs.empty() || !ws || !wsOpen) {
            return;
        }
        for (const auto& m : msgs) {
            sendSignalRaw(m);
        }
    };

    std::function<void(const std::string&)> handleSignalMessage;
    handleSignalMessage = [&](const std::string& text) {
        auto j = nlohmann::json::parse(text, nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            logLine("signaling: invalid JSON message");
            return;
        }
        const std::string type = j.value("type", std::string());
        if (type == "registered") {
            serverIceServers.clear();
            if (j.contains("iceServers")) {
                serverIceServers = parseIceServersJson(j["iceServers"]);
            }
            logLine("signaling: registered as host %s (%s) serverIce=%zu", opt.hostId.c_str(),
                    opt.hostName.c_str(), serverIceServers.size());
        } else if (type == "client_connect") {
            const std::string clientId = j.value("clientId", std::string());
            if (clientId.empty()) {
                logLine("signaling: client_connect without clientId");
                return;
            }
            const std::string clientIp = j.value("clientIp", std::string());
            const std::string clientLabel = clientIp.empty() ? clientId : clientIp;
            purgeClosedSessions();
            size_t activeCount = 0;
            for (const auto& kv : sessions) {
                if (kv.first != clientId && !kv.second->isClosed()) ++activeCount;
            }
            if (activeCount >= static_cast<size_t>(opt.maxClients)) {
                logLine("rejecting client %s (ip=%s): max_clients_reached (%zu/%d)",
                        clientId.c_str(), clientIp.c_str(), activeCount, opt.maxClients);
                diagWriteLine("rejecting client %s (ip=%s): max_clients_reached (%zu/%d)",
                              clientId.c_str(), clientIp.c_str(), activeCount, opt.maxClients);
                queueSignal(nlohmann::json{{"type", "disconnect"},
                                           {"clientId", clientId},
                                           {"reason", "max_clients_reached"}});
                if (opt.notify) {
                    const std::wstring body =
                        L"来源: " + utf8ToWide(clientLabel) + L"  当前在线: " +
                        std::to_wstring(activeCount) + L"/" +
                        std::to_wstring(opt.maxClients) + L" (已拒绝)";
                    notifyUser(L"CampusDesk — 已拒绝超限连接", body, true);
                }
                return;
            }
            const bool hadNoSessions = sessions.empty();
            auto existing = sessions.find(clientId);
            if (existing != sessions.end()) {
                existing->second->close();
                sessions.erase(existing);
                removeFileManager(clientId);
                input.releaseAll();
            }
            clientIps[clientId] = clientIp;
            std::vector<IceServerConfig> iceServers;
            if (j.contains("iceServers")) {
                auto sessionIce = parseIceServersJson(j["iceServers"]);
                iceServers = effectiveIceServers(&sessionIce);
            } else {
                iceServers = effectiveIceServers(nullptr);
            }
            const size_t sessionIceCount = iceServers.size();
            auto ftSlot = std::make_shared<std::weak_ptr<FileTransferManager>>();
            auto session = std::make_shared<RtcSession>(clientId, std::move(iceServers),
                                                        buildCallbacks(clientId, ftSlot),
                                                        opt.verbose);
            {
                FileTransferManager::Callbacks ftCb;
                std::weak_ptr<RtcSession> weakSession = session;
                ftCb.sendText = [weakSession](const std::string& jsonText) -> bool {
                    auto s = weakSession.lock();
                    return s ? s->sendFileText(jsonText) : false;
                };
                ftCb.sendBinary = [weakSession](const uint8_t* data, size_t size) -> bool {
                    auto s = weakSession.lock();
                    return s ? s->sendFileBinary(data, size) : false;
                };
                ftCb.bufferedAmount = [weakSession]() -> size_t {
                    auto s = weakSession.lock();
                    return s ? s->fileBufferedAmount() : 0;
                };
                ftCb.onClipboardImage = [&input, clientId](
                                            const uint8_t* data, size_t size, int* outW,
                                            int* outH, std::string* err) -> bool {
                    const bool ok = input.setClipboardImagePng(data, size, outW, outH, err);
                    if (ok) {
                        logLine("clipboard image synced from %s: %dx%d (%zu bytes)",
                                clientId.c_str(), outW ? *outW : 0, outH ? *outH : 0, size);
                    } else {
                        logLine("clipboard image sync failed from %s: %s", clientId.c_str(),
                                (err && !err->empty()) ? err->c_str() : "unknown");
                    }
                    return ok;
                };
                ftCb.onFileReceived = [clientId, notify = opt.notify, &notifyUser](
                                          const std::string& name, uint64_t size,
                                          const std::string& dir) {
                    logLine("client %s received file \"%s\" (%s / %llu bytes) -> %s",
                            clientId.c_str(), name.c_str(),
                            wideToUtf8(formatByteSize(size)).c_str(),
                            static_cast<unsigned long long>(size), dir.c_str());
                    diagWriteLine("file received client=%s name=\"%s\" bytes=%llu dir=%s",
                                  clientId.c_str(), name.c_str(),
                                  static_cast<unsigned long long>(size), dir.c_str());
                    if (notify) {
                        const std::wstring body = L"文件: " + utf8ToWide(name) + L"  大小: " +
                                                  formatByteSize(size) + L"  保存至: " +
                                                  utf8ToWide(dir);
                        notifyUser(L"CampusDesk — 已收到文件", body, false);
                    }
                };
                auto ftManager = std::make_shared<FileTransferManager>(
                    resolvedTransferDir,
                    static_cast<uint64_t>(opt.maxFileMb) * 1024ull * 1024ull,
                    std::move(ftCb));
                *ftSlot = ftManager;
                fileManagers[clientId] = ftManager;
            }
            session->setMeta(capture.width(), capture.height(), activeMonitor,
                             buildMonitorMetas());
            sessions[clientId] = session;
            if (hadNoSessions) {
                lastKeyframeSentAt = Clock::time_point{};
            }
            logLine("signaling: client %s connecting (ip=%s) iceServers=%zu, creating offer",
                    clientId.c_str(), clientIp.c_str(), sessionIceCount);
            if (!session->start()) {
                logLine("failed to start WebRTC session for %s", clientId.c_str());
                sessions.erase(clientId);
                clientIps.erase(clientId);
                removeFileManager(clientId);
            }
            refreshTrayStatus();
        } else if (type == "answer") {
            const std::string clientId = j.value("clientId", std::string());
            const std::string sdp = j.value("sdp", std::string());
            auto it = sessions.find(clientId);
            if (it == sessions.end()) {
                logLine("signaling: answer for unknown client %s", clientId.c_str());
            } else {
                logLine("signaling: answer from %s (%zu bytes)", clientId.c_str(), sdp.size());
                it->second->setRemoteAnswer(sdp);
            }
        } else if (type == "ice") {
            const std::string clientId = j.value("clientId", std::string());
            const std::string candidate = j.value("candidate", std::string());
            const std::string mid = j.value("mid", std::string());
            auto it = sessions.find(clientId);
            if (it != sessions.end()) {
                it->second->addRemoteCandidate(candidate, mid);
            } else {
                logLine("signaling: ice for unknown client %s", clientId.c_str());
            }
        } else if (type == "client_disconnect") {
            const std::string clientId = j.value("clientId", std::string());
            auto it = sessions.find(clientId);
            if (it != sessions.end()) {
                logLine("signaling: client %s disconnected", clientId.c_str());
                it->second->close();
                sessions.erase(it);
                removeFileManager(clientId);
                auto ipIt = clientIps.find(clientId);
                const std::string ip = ipIt != clientIps.end() ? ipIt->second : std::string();
                clientIps.erase(clientId);
                input.releaseAll();
                notifyDisconnected(clientId, ip);
                refreshTrayStatus();
            }
        } else if (type == "ws_ping") {
            queueSignal(nlohmann::json{{"type", "ws_pong"}});
        } else if (type == "ws_pong") {
            // keepalive reply, ignore
        } else if (type == "error") {
            logLine("signaling error: code=%s message=%s",
                    j.value("code", std::string()).c_str(),
                    j.value("message", std::string()).c_str());
        } else {
            logLine("signaling: unhandled message type \"%s\"", type.c_str());
        }
    };

    auto connectWs = [&]() {
        if (ws) return;
        const uint64_t gen = ++wsGen;
        rtc::WebSocket::Configuration wsConfig;
        wsConfig.disableTlsVerification = opt.insecureTls;
        if (!opt.caCert.empty()) {
            wsConfig.caCertificatePemFile = opt.caCert;
        }
        auto sock = std::make_shared<rtc::WebSocket>(std::move(wsConfig));
        ws = sock;
        wsConnecting = true;
        sock->onOpen([&wsEventMutex, &wsEvents, gen]() {
            std::lock_guard<std::mutex> lk(wsEventMutex);
            wsEvents.push_back({WsEvent::Type::Open, {}, gen});
        });
        sock->onClosed([&wsEventMutex, &wsEvents, gen]() {
            std::lock_guard<std::mutex> lk(wsEventMutex);
            wsEvents.push_back({WsEvent::Type::Closed, {}, gen});
        });
        sock->onError([&wsEventMutex, &wsEvents, gen](std::string error) {
            std::lock_guard<std::mutex> lk(wsEventMutex);
            wsEvents.push_back({WsEvent::Type::Error, std::move(error), gen});
        });
        sock->onMessage([&wsEventMutex, &wsEvents, gen](rtc::message_variant data) {
            if (std::holds_alternative<std::string>(data)) {
                std::lock_guard<std::mutex> lk(wsEventMutex);
                wsEvents.push_back(
                    {WsEvent::Type::Message, std::get<std::string>(data), gen});
            }
        });
        logLine("connecting to signaling server %s", opt.server.c_str());
        try {
            sock->open(opt.server);
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> lk(wsEventMutex);
            wsEvents.push_back({WsEvent::Type::Error, e.what(), gen});
        } catch (...) {
            std::lock_guard<std::mutex> lk(wsEventMutex);
            wsEvents.push_back({WsEvent::Type::Error, "unknown error", gen});
        }
    };

    auto teardownWs = [&](const char* reason) {
        logLine("signaling connection lost (%s); retrying in 3s", reason);
        wsOpen = false;
        wsConnecting = false;
        ++wsGen; // ignore late events from the old socket
        if (ws) {
            try {
                ws->close();
            } catch (...) {
            }
            ws.reset();
        }
        closeAllSessions();
        refreshTrayStatus();
        {
            std::lock_guard<std::mutex> lk(signalMutex);
            signalQueue.clear();
        }
        serverIceServers.clear();
        nextWsAttempt = Clock::now() + std::chrono::seconds(3);
    };

    auto processWsEvents = [&]() {
        std::deque<WsEvent> events;
        {
            std::lock_guard<std::mutex> lk(wsEventMutex);
            events.swap(wsEvents);
        }
        for (auto& ev : events) {
            if (ev.gen != wsGen) continue;
            switch (ev.type) {
                case WsEvent::Type::Open: {
                    wsOpen = true;
                    wsConnecting = false;
                    logLine("signaling connected");
                    nlohmann::json reg;
                    reg["type"] = "register";
                    reg["role"] = "host";
                    reg["hostId"] = opt.hostId;
                    reg["hostName"] = opt.hostName;
                    reg["token"] = opt.token;
                    reg["screen"] = {{"width", capture.width()}, {"height", capture.height()}};
                    queueSignal(reg);
                    break;
                }
                case WsEvent::Type::Message:
                    handleSignalMessage(ev.data);
                    break;
                case WsEvent::Type::Error:
                    logLine("signaling error: %s", ev.data.c_str());
                    if (wsOpen || wsConnecting) {
                        teardownWs("error");
                    }
                    break;
                case WsEvent::Type::Closed:
                    if (wsOpen || wsConnecting) {
                        teardownWs("closed");
                    }
                    break;
            }
        }
    };

    auto checkResync = [&]() {
        std::lock_guard<std::mutex> lk(resyncMutex);
        if (resyncPending && Clock::now() >= resyncAt) {
            resyncPending = false;
            keyframeNeeded.store(true);
        }
    };

    auto consumeKeyframe = [&]() -> bool {
        checkResync();
        if (!keyframeNeeded.load()) return false;
        const auto now = Clock::now();
        if (lastKeyframeSentAt != Clock::time_point{} &&
            now - lastKeyframeSentAt < std::chrono::milliseconds(1000)) {
            return false;
        }
        if (!keyframeNeeded.exchange(false)) return false;
        lastKeyframeSentAt = now;
        return true;
    };

    // Encoded frame statistics (sliding 0.5s window).
    auto statWindowStart = Clock::now();
    uint64_t statWindowFrames = 0;
    uint64_t statWindowBytes = 0;

    // Timestamp helper (90 kHz).
    RtpTimestampClock rtpClock(qpcFreq.QuadPart);
    auto computeTs90k = [&](int64_t qpc) -> uint32_t { return rtpClock.next(qpc); };

    // Cached last captured frame (BGRA, contiguous).
    std::vector<uint8_t> cachedFrame;
    int cachedW = 0;
    int cachedH = 0;
    int cachedStride = 0;
    bool haveCachedFrame = false;

    uint64_t encodeTimingCount = 0;
    double encodeTimingSumMs = 0.0;

    // 1-Hz diagnostic flight recorder window (main-thread owned).
    DiagWindow diagWin;
    auto drainSessionStats = [&](uint64_t& pli, uint64_t& kfCmd, uint64_t& inputRecv,
                                 uint64_t& drops, uint64_t& nackRecv, uint64_t& rtpSent,
                                 uint64_t& maxRtpBytes) {
        for (auto& kv : sessions) {
            const RtcSessionStats s = kv.second->takeStats();
            pli += s.pli;
            kfCmd += s.kfCmd;
            inputRecv += s.inputRecv;
            drops += s.backpressureDrops;
            nackRecv += s.nackRecv;
            rtpSent += s.rtpSent;
            if (s.maxRtpBytes > maxRtpBytes) maxRtpBytes = s.maxRtpBytes;
        }
    };
    auto emitDiagSummary = [&]() {
        uint64_t pli = 0;
        uint64_t kfCmd = 0;
        uint64_t inputRecv = 0;
        uint64_t drops = 0;
        uint64_t nackRecv = 0;
        uint64_t rtpSent = 0;
        uint64_t maxRtpBytes = 0;
        drainSessionStats(pli, kfCmd, inputRecv, drops, nackRecv, rtpSent, maxRtpBytes);
        const double avgCapMs =
            diagWin.capMsCount > 0 ? diagWin.capMsSum / static_cast<double>(diagWin.capMsCount) : 0.0;
        const double avgConvMs =
            diagWin.convMsCount > 0 ? diagWin.convMsSum / static_cast<double>(diagWin.convMsCount) : 0.0;
        const double avgEncMs =
            diagWin.encMsCount > 0 ? diagWin.encMsSum / static_cast<double>(diagWin.encMsCount) : 0.0;
        diagWriteLine(
            "SEC capOk=%llu capTimeout=%llu capAccessLost=%llu capErr=%llu "
            "encOk=%llu encFail=%llu encEmpty=%llu "
            "sentFrames=%llu sentKf=%llu sentBytes=%llu maxFrameBytes=%llu "
            "avgCapMs=%.2f maxCapMs=%.2f avgConvMs=%.2f maxConvMs=%.2f "
            "avgEncMs=%.2f maxEncMs=%.2f maxLoopGapMs=%.1f "
            "pliRecv=%llu kfCmdRecv=%llu inputRecv=%llu backpressureDrops=%llu "
            "nackRecv=%llu rtpSent=%llu maxRtpBytes=%llu idleKa=%llu",
            static_cast<unsigned long long>(diagWin.capOk),
            static_cast<unsigned long long>(diagWin.capTimeout),
            static_cast<unsigned long long>(diagWin.capAccessLost),
            static_cast<unsigned long long>(diagWin.capErr),
            static_cast<unsigned long long>(diagWin.encOk),
            static_cast<unsigned long long>(diagWin.encFail),
            static_cast<unsigned long long>(diagWin.encEmpty),
            static_cast<unsigned long long>(diagWin.sentFrames),
            static_cast<unsigned long long>(diagWin.sentKf),
            static_cast<unsigned long long>(diagWin.sentBytes),
            static_cast<unsigned long long>(diagWin.maxFrameBytes), avgCapMs, diagWin.capMsMax,
            avgConvMs, diagWin.convMsMax, avgEncMs, diagWin.encMsMax, diagWin.maxLoopGapMs,
            static_cast<unsigned long long>(pli), static_cast<unsigned long long>(kfCmd),
            static_cast<unsigned long long>(inputRecv),
            static_cast<unsigned long long>(drops), static_cast<unsigned long long>(nackRecv),
            static_cast<unsigned long long>(rtpSent),
            static_cast<unsigned long long>(maxRtpBytes),
            static_cast<unsigned long long>(diagWin.idleKeepalive));
        diagWin = DiagWindow{};
    };

    Clock::time_point lastEncodeErrorLog{};
    Clock::time_point lastKeyframePendingLog{};
    auto encodeAndSend = [&](const uint8_t* data, int w, int h, int stride, int64_t qpc,
                             bool force) -> bool {
        EncodedFrame out;
        std::string encErr;
        const auto encodeStart = Clock::now();
        if (!encoder.encode(data, w, h, stride, force, out, &encErr)) {
            ++diagWin.encFail;
            diagWriteLine("encode failed: %s force=%d", encErr.c_str(), force ? 1 : 0);
            const auto now = Clock::now();
            if (now - lastEncodeErrorLog > std::chrono::seconds(1)) {
                lastEncodeErrorLog = now;
                logLine("encode failed: %s", encErr.c_str());
            }
            return false;
        }
        const auto encodeEnd = Clock::now();
        {
            const double convMs = encoder.lastConvertMs();
            const double encMs = encoder.lastEncodeMs();
            diagWin.convMsSum += convMs;
            ++diagWin.convMsCount;
            if (convMs > diagWin.convMsMax) diagWin.convMsMax = convMs;
            diagWin.encMsSum += encMs;
            ++diagWin.encMsCount;
            if (encMs > diagWin.encMsMax) diagWin.encMsMax = encMs;
            if (encMs > 40.0) {
                diagWriteLine("encodeMs=%.2f > 40ms convMs=%.2f force=%d", encMs, convMs,
                              force ? 1 : 0);
            }
        }
        if (out.data.empty()) {
            ++diagWin.encEmpty;
            return false;
        }
        ++diagWin.encOk;
        if (force) {
            diagWriteLine("FORCE_RESULT force=1 actualKey=%d bytes=%zu encMs=%.2f",
                          out.keyframe ? 1 : 0, out.data.size(), encoder.lastEncodeMs());
        }
        if (out.data.size() > 300000) {
            diagWriteLine("frameBytes=%zu > 300000 keyframe=%d", out.data.size(),
                          out.keyframe ? 1 : 0);
        }

        const uint32_t ts = computeTs90k(qpc);
        int sentTo = 0;
        const auto sendStart = Clock::now();
        for (auto& kv : sessions) {
            RtcSession& s = *kv.second;
            if (!s.isClosed() && s.isVideoOpen()) {
                if (s.sendVideoFrame(out.data.data(), out.data.size(), ts)) {
                    ++sentTo;
                }
            }
        }
        const auto sendEnd = Clock::now();
        if (sentTo > 0) {
            const auto sentAt = Clock::now();
            lastVideoSentAt = sentAt;
            ++diagWin.sentFrames;
            if (out.keyframe) {
                ++diagWin.sentKf;
                lastKeyframeSentAt = sentAt;
            }
            diagWin.sentBytes += out.data.size();
            if (out.data.size() > diagWin.maxFrameBytes) {
                diagWin.maxFrameBytes = out.data.size();
            }
        }

        const double encodeMs = std::chrono::duration<double, std::milli>(encodeEnd - encodeStart).count();
        const double sendMs = std::chrono::duration<double, std::milli>(sendEnd - sendStart).count();
        encodeTimingCount += 1;
        encodeTimingSumMs += encodeMs;

        ++statWindowFrames;
        statWindowBytes += out.data.size();
        const auto statNow = Clock::now();
        const double elapsedSec = std::chrono::duration<double>(statNow - statWindowStart).count();
        if ((statWindowFrames > 0 && elapsedSec >= 0.5) || (statWindowFrames == 0 && elapsedSec >= 1.0)) {
            const double denom = elapsedSec > 0.001 ? elapsedSec : 0.001;
            statFps.store(static_cast<int>(std::llround(static_cast<double>(statWindowFrames) / denom)));
            statKbps.store(static_cast<int>(std::llround(
                static_cast<double>(statWindowBytes) * 8.0 / 1000.0 / denom)));
            if (opt.verbose) {
                const double avgEncodeMs =
                    encodeTimingCount > 0 ? encodeTimingSumMs / static_cast<double>(encodeTimingCount) : 0.0;
                logLine("frame: encode=%.2fms avg_encode=%.2fms send=%.2fms size=%zu keyframe=%d sentTo=%d fps=%d kbps=%d",
                        encodeMs, avgEncodeMs, sendMs, out.data.size(), out.keyframe ? 1 : 0,
                        sentTo, statFps.load(), statKbps.load());
            }
            encodeTimingCount = 0;
            encodeTimingSumMs = 0.0;
            statWindowStart = statNow;
            statWindowFrames = 0;
            statWindowBytes = 0;
        }
        (void)sentTo;
        return true;
    };

    logLine("host ready: hostId=%s name=\"%s\" server=%s selfStun=%zu token=%s maxClients=%d notify=%d",
            opt.hostId.c_str(), opt.hostName.c_str(), opt.server.c_str(), opt.stun.size(),
            opt.token.empty() ? "<empty>" : "<set>", opt.maxClients, opt.notify ? 1 : 0);

    const auto frameInterval = std::chrono::microseconds(1000000 / std::max(1, opt.fps));
    Clock::time_point nextFrameDeadline{};
    bool haveDeadline = false;
    Clock::time_point diagWindowStart{};
    Clock::time_point diagLastLoop{};
    bool diagWindowActive = false;

    Clock::time_point lastCursorSendAt{};
    POINT lastCursorPt{INT_MIN, INT_MIN};
    bool lastCursorInside = false;
    int lastCursorMonitor = -1;

    while (g_running.load()) {
        if (!ws && Clock::now() >= nextWsAttempt) {
            connectWs();
        }

        processWsEvents();
        flushSignals();
        purgeClosedSessions();
        if (disconnectAllRequested.exchange(false)) {
            logLine("tray: disconnect all requested");
            closeAllSessions();
            input.releaseAll();
            clientIps.clear();
            connectedNotified.clear();
            refreshTrayStatus();
            notifyUser(L"CampusDesk — 已断开全部连接", L"已断开全部远程控制连接", false);
        }
        // Notify once per client when its video track becomes open.
        for (auto& kv : sessions) {
            if (kv.second->isClosed() || !kv.second->isVideoOpen()) continue;
            if (connectedNotified.count(kv.first)) continue;
            connectedNotified[kv.first] = true;
            refreshTrayStatus();
            if (!opt.notify) continue;
            auto ipIt = clientIps.find(kv.first);
            const std::string label =
                (ipIt != clientIps.end() && !ipIt->second.empty()) ? ipIt->second : kv.first;
            const std::wstring body = L"来源: " + utf8ToWide(label) + L"  当前在线: " +
                                      std::to_wstring(sessions.size()) + L"/" +
                                      std::to_wstring(opt.maxClients);
            notifyUser(L"CampusDesk — 远控设备已连入", body, false);
        }
        checkResync();

        // Live monitor switch requested by a client over the control DataChannel.
        {
            const int req = requestedMonitor.exchange(-1);
            if (req >= 0 && req != activeMonitor) {
                const int prevMonitor = activeMonitor;
                const int prevW = capture.width();
                const int prevH = capture.height();
                std::string swErr;
                if (!capture.init(req, &swErr)) {
                    logLine("monitor switch to %d failed: %s; restoring monitor %d", req,
                            swErr.c_str(), prevMonitor);
                    std::string restErr;
                    if (capture.init(prevMonitor, &restErr)) {
                        input.setMonitorRect(capture.monitorRect());
                    } else {
                        logLine("failed to restore monitor %d: %s", prevMonitor,
                                restErr.c_str());
                    }
                } else {
                    input.setMonitorRect(capture.monitorRect());
                    MfEncoder::Config newCfg =
                        makeEncoderConfig(capture.width(), capture.height(), opt);
                    std::string encErr;
                    if (!encoder.init(newCfg, &encErr)) {
                        logLine("monitor switch encoder init failed: %s; restoring monitor %d",
                                encErr.c_str(), prevMonitor);
                        std::string restErr;
                        if (capture.init(prevMonitor, &restErr)) {
                            input.setMonitorRect(capture.monitorRect());
                            MfEncoder::Config prevCfg = makeEncoderConfig(prevW, prevH, opt);
                            std::string encRestErr;
                            if (!encoder.init(prevCfg, &encRestErr)) {
                                logLine("failed to restore encoder: %s", encRestErr.c_str());
                            }
                        } else {
                            logLine("failed to restore monitor %d: %s", prevMonitor,
                                    restErr.c_str());
                        }
                    } else {
                        activeMonitor = req;
                        {
                            std::lock_guard<std::mutex> lk(encoderInfoMutex);
                            encoderLabel = encoder.encoderName();
                        }
                        cachedFrame.clear();
                        cachedW = 0;
                        cachedH = 0;
                        cachedStride = 0;
                        haveCachedFrame = false;
                        haveDeadline = false;
                        keyframeNeeded.store(true);
                        lastKeyframeSentAt = Clock::time_point{};
                        {
                            std::lock_guard<std::mutex> lk(resyncMutex);
                            resyncPending = true;
                            resyncAt = Clock::now() + std::chrono::milliseconds(500);
                        }
                        const auto metas = buildMonitorMetas();
                        for (auto& kv : sessions) {
                            kv.second->setMeta(capture.width(), capture.height(), activeMonitor,
                                               metas);
                        }
                        logLine(
                            "switched capture to monitor %d: logical=%dx%d rotation=%s raw=%dx%d "
                            "encoder=%s %dx%d",
                            activeMonitor, capture.width(), capture.height(),
                            DxgiCapture::rotationName(capture.rotation()), capture.sourceWidth(),
                            capture.sourceHeight(), encoder.encoderName().c_str(), encoder.width(),
                            encoder.height());
                    }
                }
            }
        }

        // Bidirectional clipboard sync while any client is connected.
        if (!sessions.empty()) {
            std::string clip;
            if (input.pollClipboardChange(clip)) {
                for (auto& kv : sessions) {
                    kv.second->sendClipboard(clip);
                }
            }
        }

        // Host cursor position telemetry over the unreliable mouse-move DataChannel.
        if (!sessions.empty()) {
            const auto cursorNow = Clock::now();
            bool needInitialCursor = false;
            for (const auto& kv : sessions) {
                if (!kv.second->isClosed() && kv.second->isMouseOpen() &&
                    !cursorInitialSent[kv.first]) {
                    needInitialCursor = true;
                    break;
                }
            }
            if (needInitialCursor || activeMonitor != lastCursorMonitor ||
                cursorNow - lastCursorSendAt >= std::chrono::milliseconds(33)) {
                POINT pt{};
                if (GetCursorPos(&pt)) {
                    double nx = 0.0;
                    double ny = 0.0;
                    bool inside = false;
                    normalizeCursorToRect(pt, capture.monitorRect(), nx, ny, inside);
                    const bool changed =
                        activeMonitor != lastCursorMonitor ||
                        std::abs(pt.x - lastCursorPt.x) >= 2 ||
                        std::abs(pt.y - lastCursorPt.y) >= 2 || inside != lastCursorInside;
                    if (changed || needInitialCursor) {
                        for (auto& kv : sessions) {
                            if (kv.second->isClosed() || !kv.second->isMouseOpen()) continue;
                            if (!changed && cursorInitialSent[kv.first]) continue;
                            if (kv.second->sendCursorPos(nx, ny, inside)) {
                                cursorInitialSent[kv.first] = true;
                            }
                        }
                        if (changed) {
                            lastCursorPt = pt;
                            lastCursorInside = inside;
                            lastCursorMonitor = activeMonitor;
                            lastCursorSendAt = cursorNow;
                        }
                    }
                }
            }
        }

        // Update idle statistics so pong reflects reality when the desktop is static.
        {
            const auto now = Clock::now();
            const double elapsedSec = std::chrono::duration<double>(now - statWindowStart).count();
            if (statWindowFrames == 0 && elapsedSec >= 1.0) {
                statFps.store(0);
                statKbps.store(0);
                statWindowStart = now;
            }
        }

        bool anyVideo = false;
        for (auto& kv : sessions) {
            if (!kv.second->isClosed() && kv.second->isVideoOpen()) {
                anyVideo = true;
                break;
            }
        }

        if (!anyVideo) {
            haveDeadline = false;
            lastVideoSentAt = Clock::time_point{};
            rtpClock.reset();
            diagWindowActive = false;
            diagLastLoop = Clock::time_point{};
            diagWin = DiagWindow{};
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        const auto now = Clock::now();
        if (!diagWindowActive) {
            diagWindowActive = true;
            diagWindowStart = now;
            diagLastLoop = Clock::time_point{};
        }
        if (diagLastLoop != Clock::time_point{}) {
            const double gapMs =
                std::chrono::duration<double, std::milli>(now - diagLastLoop).count();
            if (gapMs > diagWin.maxLoopGapMs) diagWin.maxLoopGapMs = gapMs;
        }
        diagLastLoop = now;
        if (now - diagWindowStart >= std::chrono::seconds(1)) {
            emitDiagSummary();
            diagWindowStart = now;
        }
        int waitMs = 16;
        if (haveDeadline && now < nextFrameDeadline) {
            const auto remUs = std::chrono::duration_cast<std::chrono::microseconds>(
                                   nextFrameDeadline - now)
                                   .count();
            const int remMs = static_cast<int>((remUs + 999) / 1000);
            waitMs = std::clamp(remMs, 1, 16);
        }
        if (static_cast<int>(frameInterval.count() / 1000) < waitMs &&
            (!haveDeadline || now >= nextFrameDeadline)) {
            waitMs = std::clamp(static_cast<int>(frameInterval.count() / 1000), 1, 16);
        }

        FrameView view{};
        std::string captureError;
        CaptureResult res = capture.acquireFrame(waitMs, view, &captureError);

        // First frame after a (re)connect / keyframe request: retry with a
        // short wait so the initial snapshot is picked up promptly.
        if (res == CaptureResult::Timeout && keyframeNeeded.load() && !haveCachedFrame) {
            res = capture.acquireFrame(16, view, &captureError);
        }

        if (res == CaptureResult::Timeout) {
            ++diagWin.capTimeout;
            // On an idle desktop, still emit requested keyframes from the cached frame.
            checkResync();
            if (keyframeNeeded.load() && haveCachedFrame && !cachedFrame.empty()) {
                if (consumeKeyframe()) {
                    const auto frameSlotStart = Clock::now();
                    LARGE_INTEGER qpcNow{};
                    QueryPerformanceCounter(&qpcNow);
                    if (!encodeAndSend(cachedFrame.data(), cachedW, cachedH, cachedStride,
                                       qpcNow.QuadPart, true)) {
                        keyframeNeeded.store(true);
                        lastKeyframeSentAt = Clock::time_point{};
                    } else {
                        const auto afterEncode = Clock::now();
                        const auto scheduledNext = frameSlotStart + frameInterval;
                        nextFrameDeadline =
                            (scheduledNext > afterEncode) ? scheduledNext : afterEncode;
                        haveDeadline = true;
                    }
                }
            } else if (keyframeNeeded.load()) {
                const auto tNow = Clock::now();
                if (tNow - lastKeyframePendingLog >= std::chrono::seconds(1)) {
                    lastKeyframePendingLog = tNow;
                    logLine("keyframe pending: no captured frame yet, retrying");
                }
            } else if (haveCachedFrame && !cachedFrame.empty()) {
                // Static desktop keepalive: emit a tiny P-frame (~0.5-3 KB) every 500ms
                // so Chromium's 3s no-frame PLI watchdog stays quiet and the receiver
                // jitter buffer stays low (~5-15ms) instead of inflating to 1.7-2.0s.
                const auto idleNow = Clock::now();
                if (lastVideoSentAt == Clock::time_point{} ||
                    idleNow - lastVideoSentAt >= std::chrono::milliseconds(500)) {
                    const auto frameSlotStart = idleNow;
                    LARGE_INTEGER qpcNow{};
                    QueryPerformanceCounter(&qpcNow);
                    if (encodeAndSend(cachedFrame.data(), cachedW, cachedH, cachedStride,
                                      qpcNow.QuadPart, false)) {
                        ++diagWin.idleKeepalive;
                        const auto afterEncode = Clock::now();
                        const auto scheduledNext = frameSlotStart + frameInterval;
                        nextFrameDeadline =
                            (scheduledNext > afterEncode) ? scheduledNext : afterEncode;
                        haveDeadline = true;
                    }
                }
            }
            continue;
        }
        if (res == CaptureResult::AccessLost) {
            ++diagWin.capAccessLost;
            diagWriteLine("capture access_lost: %s", captureError.c_str());
            logLine("capture: %s", captureError.c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (res == CaptureResult::Error) {
            ++diagWin.capErr;
            diagWriteLine("capture error: %s", captureError.c_str());
            logLine("capture error: %s", captureError.c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }
        ++diagWin.capOk;
        {
            const double capMs = capture.lastCaptureMs();
            diagWin.capMsSum += capMs;
            ++diagWin.capMsCount;
            if (capMs > diagWin.capMsMax) diagWin.capMsMax = capMs;
        }

        // Cap frame rate: if a new frame arrived early, hold it until its slot.
        const auto frameNow = Clock::now();
        if (haveDeadline && frameNow < nextFrameDeadline) {
            std::this_thread::sleep_until(nextFrameDeadline);
        }
        const auto frameSlotStart = Clock::now();

        input.setMonitorRect(capture.monitorRect());

        if (view.width != encoder.width() || view.height != encoder.height() ||
            view.width != cachedW || view.height != cachedH) {
            if (view.width != encoder.width() || view.height != encoder.height()) {
                logLine("resolution change: capture %dx%d (encoder was %dx%d), reinitializing",
                        view.width, view.height, encoder.width(), encoder.height());
                MfEncoder::Config newCfg = makeEncoderConfig(view.width, view.height, opt);
                std::string reErr;
                if (encoder.init(newCfg, &reErr)) {
                    {
                        std::lock_guard<std::mutex> lk(encoderInfoMutex);
                        encoderLabel = encoder.encoderName();
                    }
                    keyframeNeeded.store(true);
                    const auto metas = buildMonitorMetas();
                    for (auto& kv : sessions) {
                        kv.second->setMeta(view.width, view.height, activeMonitor, metas);
                    }
                    logLine("encoder reinitialized: %s %dx%d", encoder.encoderName().c_str(),
                            encoder.width(), encoder.height());
                } else {
                    logLine("encoder reinitialization failed: %s", reErr.c_str());
                }
            }
            cachedW = view.width;
            cachedH = view.height;
            cachedStride = cachedW * 4;
            cachedFrame.resize(static_cast<size_t>(cachedW) * static_cast<size_t>(cachedH) * 4);
        }

        for (int y = 0; y < cachedH; ++y) {
            std::memcpy(cachedFrame.data() + static_cast<size_t>(y) * static_cast<size_t>(cachedStride),
                        view.data + static_cast<size_t>(y) * static_cast<size_t>(view.stride),
                        static_cast<size_t>(cachedStride));
        }
        haveCachedFrame = true;

        const bool force = consumeKeyframe();
        if (!encodeAndSend(cachedFrame.data(), cachedW, cachedH, cachedStride, view.qpc, force) &&
            force) {
            keyframeNeeded.store(true);
            lastKeyframeSentAt = Clock::time_point{};
        }

        const auto afterEncode = Clock::now();
        const auto scheduledNext = frameSlotStart + frameInterval;
        nextFrameDeadline = (scheduledNext > afterEncode) ? scheduledNext : afterEncode;
        haveDeadline = true;
    }

    logLine("shutting down...");
    wsOpen = false;
    if (ws) {
        try {
            ws->close();
        } catch (...) {
        }
        ws.reset();
    }
    closeAllSessions();
    input.releaseAll();
    trayIcon.stop();
    encoder.shutdown();
    capture.shutdown();
    if (coInit) CoUninitialize();
    logLine("exit");
    diagClose();
    return exitCode;
}
