#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <rtc/rtc.hpp>

// Owns one client's libdatachannel PeerConnection, sendonly H.264 video track,
// and the "mouse-move" / "control" DataChannels.
class RtcSession {
public:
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
    };

    RtcSession(std::string clientId, std::vector<std::string> iceServers, Callbacks callbacks);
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
    bool isClosed() const { return m_closed.load(std::memory_order_relaxed); }

    // Sends an Annex-B access unit on the video track.
    bool sendVideoFrame(const uint8_t* data, size_t size, uint32_t ts90k);
    // Sends {"t":"clip","text":...} on the control channel.
    bool sendClipboard(const std::string& text);
    // Stores the screen size and sends {"t":"meta","w":..,"h":..} when control is open.
    void setMeta(int width, int height);

    void close();

private:
    void handleMessage(const std::string& text);
    bool sendControlJson(const std::string& payload);
    void sendMetaIfReady();

    std::string m_clientId;
    std::vector<std::string> m_iceServers;
    Callbacks m_callbacks;

    mutable std::mutex m_channelMutex;
    std::shared_ptr<rtc::PeerConnection> m_pc;
    std::shared_ptr<rtc::Track> m_videoTrack;
    std::shared_ptr<rtc::DataChannel> m_mouseChannel;
    std::shared_ptr<rtc::DataChannel> m_controlChannel;
    std::shared_ptr<rtc::RtpPacketizationConfig> m_rtpConfig;

    std::mutex m_metaMutex;
    int m_metaW = 0;
    int m_metaH = 0;

    std::atomic<bool> m_videoOpen{false};
    std::atomic<bool> m_controlOpen{false};
    std::atomic<bool> m_closed{false};
    std::atomic<bool> m_closing{false};
};
