#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <rtc/rtc.hpp>

struct MonitorMeta {
    int id = 0;
    int w = 0;
    int h = 0;
    bool primary = false;
};

// Per-session diagnostic counters drained by the host's 1-Hz flight recorder.
struct RtcSessionStats {
    uint64_t pli = 0;
    uint64_t kfCmd = 0;
    uint64_t inputRecv = 0;
    uint64_t backpressureDrops = 0;
    uint64_t nackRecv = 0;
    uint64_t rtpSent = 0;
    uint64_t maxRtpBytes = 0;
};

struct IceServerConfig {
    std::string url;
    std::string username;
    std::string credential;
};

// Owns one client's libdatachannel PeerConnection, sendonly H.264 video track,
// and the "mouse-move" / "control" DataChannels.
class RtcSession {
public:
    // 1150 + 12 RTP + 10 SRTP tag + 8 UDP + 40 IPv6 = 1220 bytes <= 1280 MTU.
    static constexpr uint16_t kMaxH264FragmentSize = 1150;

    struct Callbacks {
        std::function<void(const std::string& sdp)> onLocalOffer;
        std::function<void(const std::string& candidate, const std::string& mid)> onLocalCandidate;
        std::function<void()> onClosed;
        std::function<void()> onVideoOpen;
        std::function<void()> onVideoClosed;
        std::function<void()> onKeyframeRequest;

        std::function<void(double x, double y)> onMouseMove;
        std::function<void(int dx, int dy)> onMouseRelative;
        std::function<void(int button, bool down, std::optional<double> x,
                           std::optional<double> y)> onMouseButton;
        std::function<void(int dx, int dy)> onMouseWheel;
        std::function<void(const std::string& code, int vk, bool down)> onKey;
        std::function<void(const std::string& text)> onText;
        std::function<void()> onReset;
        std::function<void(const std::string& text)> onClipboard;
        // Returns the JSON pong payload for a ping timestamp.
        std::function<std::string(uint64_t ts)> onPing;
        std::function<void(int monitorId)> onSwitchMonitor;
        // Immediate diagnostic line for the host's flight recorder.
        std::function<void(const std::string& line)> onDiag;

        std::function<void()> onFileOpen;
        std::function<void()> onFileClosed;
        std::function<void(const std::string& text)> onFileText;
        std::function<void(const uint8_t* data, size_t size)> onFileBinary;
    };

    RtcSession(std::string clientId, std::vector<IceServerConfig> iceServers, Callbacks callbacks,
               bool verbose = false);
    ~RtcSession();
    RtcSession(const RtcSession&) = delete;
    RtcSession& operator=(const RtcSession&) = delete;

    // Creates the PeerConnection, video track, data channels and sends the offer.
    bool start();

    void setRemoteAnswer(const std::string& sdp);
    void addRemoteCandidate(const std::string& candidate, const std::string& mid);

    const std::string& clientId() const { return m_clientId; }
    bool isVideoOpen() const { return m_videoOpen.load(std::memory_order_relaxed); }
    bool isControlOpen() const { return m_controlOpen.load(std::memory_order_relaxed); }
    bool isMouseOpen() const { return m_mouseOpen.load(std::memory_order_relaxed); }
    bool isClosed() const { return m_closed.load(std::memory_order_relaxed); }
    bool isFileOpen() const;

    bool sendFileText(const std::string& payload);
    bool sendFileBinary(const uint8_t* data, size_t size);
    size_t fileBufferedAmount() const;

    // True when the outgoing video buffer is backed up beyond the threshold.
    bool isCongested() const;
    // Sends an Annex-B access unit on the video track.
    bool sendVideoFrame(const uint8_t* data, size_t size, uint32_t ts90k);
    // Sends {"t":"cur","x":...,"y":...,"in":...} on the mouse-move channel.
    bool sendCursorPos(double x, double y, bool inside);
    // Sends {"t":"clip","text":...} on the control channel.
    bool sendClipboard(const std::string& text);
    // Stores the screen/monitor metadata and sends {"t":"meta",...} when control is open.
    void setMeta(int width, int height, int monitorId, const std::vector<MonitorMeta>& monitors);

    void close();

    // Atomically reads and resets the per-session diagnostic counters.
    RtcSessionStats takeStats();

private:
    static constexpr size_t kBackpressureBytes = 512 * 1024;

    void handleMessage(const std::string& text);
    bool sendControlJson(const std::string& payload);
    void sendMetaIfReady();
    void emitDiag(const std::string& line);

    std::string m_clientId;
    std::vector<IceServerConfig> m_iceServers;
    Callbacks m_callbacks;
    bool m_verbose = false;

    mutable std::mutex m_channelMutex;
    std::shared_ptr<rtc::PeerConnection> m_pc;
    std::shared_ptr<rtc::Track> m_videoTrack;
    std::shared_ptr<rtc::DataChannel> m_mouseChannel;
    std::shared_ptr<rtc::DataChannel> m_controlChannel;
    std::shared_ptr<rtc::DataChannel> m_fileChannel;
    std::shared_ptr<rtc::RtpPacketizationConfig> m_rtpConfig;
    std::shared_ptr<rtc::RtcpSrReporter> m_srReporter;
    std::chrono::steady_clock::time_point m_lastSrTime{};

    std::mutex m_metaMutex;
    int m_metaW = 0;
    int m_metaH = 0;
    int m_metaMonitor = 0;
    std::vector<MonitorMeta> m_metaMonitors;

    std::atomic<bool> m_videoOpen{false};
    std::atomic<bool> m_mouseOpen{false};
    std::atomic<bool> m_controlOpen{false};
    std::atomic<bool> m_fileOpen{false};
    std::atomic<bool> m_closed{false};
    std::atomic<bool> m_closing{false};

    std::atomic<uint64_t> m_statPli{0};
    std::atomic<uint64_t> m_statKfCmd{0};
    std::atomic<uint64_t> m_statInputRecv{0};
    std::atomic<uint64_t> m_statBackpressureDrops{0};
    std::atomic<uint64_t> m_statNackRecv{0};
    std::atomic<uint64_t> m_statRtpSent{0};
    std::atomic<uint64_t> m_statMaxRtpBytes{0};
};
