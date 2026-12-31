#include "rtc/rtc_session.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <utility>

#include <nlohmann/json.hpp>

namespace {

double getDouble(const nlohmann::json& j, const char* key, double def) {
    if (!j.contains(key)) return def;
    const auto& v = j[key];
    if (v.is_number()) return v.get<double>();
    if (v.is_boolean()) return v.get<bool>() ? 1.0 : 0.0;
    return def;
}

int getInt(const nlohmann::json& j, const char* key, int def) {
    if (!j.contains(key)) return def;
    const auto& v = j[key];
    if (v.is_number_integer()) return v.get<int>();
    if (v.is_number_unsigned()) return static_cast<int>(v.get<unsigned int>());
    if (v.is_number_float()) return static_cast<int>(v.get<double>());
    if (v.is_boolean()) return v.get<bool>() ? 1 : 0;
    return def;
}

bool getBool(const nlohmann::json& j, const char* key, bool def) {
    if (!j.contains(key)) return def;
    const auto& v = j[key];
    if (v.is_boolean()) return v.get<bool>();
    if (v.is_number()) return v.get<double>() != 0.0;
    return def;
}

uint64_t getU64(const nlohmann::json& j, const char* key, uint64_t def) {
    if (!j.contains(key)) return def;
    const auto& v = j[key];
    if (v.is_number_unsigned()) return v.get<uint64_t>();
    if (v.is_number_integer()) {
        const int64_t s = v.get<int64_t>();
        return s < 0 ? 0 : static_cast<uint64_t>(s);
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        return d < 0 ? 0 : static_cast<uint64_t>(d);
    }
    return def;
}

std::string dumpJson(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

constexpr const char* kH264Fmtp =
    "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f";

// True when the Annex-B access unit contains an IDR slice (NAL type 5).
bool looksLikeKeyframe(const uint8_t* data, size_t size) {
    size_t i = 0;
    while (i + 3 <= size) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            const size_t pos = i + 3;
            if (pos < size && (data[pos] & 0x1F) == 5) return true;
            i = pos;
        } else if (i + 4 <= size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 &&
                   data[i + 3] == 1) {
            const size_t pos = i + 4;
            if (pos < size && (data[pos] & 0x1F) == 5) return true;
            i = pos;
        } else {
            ++i;
        }
    }
    return false;
}

const char* stateName(rtc::PeerConnection::State state) {
    switch (state) {
        case rtc::PeerConnection::State::New: return "New";
        case rtc::PeerConnection::State::Connecting: return "Connecting";
        case rtc::PeerConnection::State::Connected: return "Connected";
        case rtc::PeerConnection::State::Disconnected: return "Disconnected";
        case rtc::PeerConnection::State::Failed: return "Failed";
        case rtc::PeerConnection::State::Closed: return "Closed";
    }
    return "Unknown";
}

const char* iceStateName(rtc::PeerConnection::IceState state) {
    switch (state) {
        case rtc::PeerConnection::IceState::New: return "New";
        case rtc::PeerConnection::IceState::Checking: return "Checking";
        case rtc::PeerConnection::IceState::Connected: return "Connected";
        case rtc::PeerConnection::IceState::Completed: return "Completed";
        case rtc::PeerConnection::IceState::Failed: return "Failed";
        case rtc::PeerConnection::IceState::Disconnected: return "Disconnected";
        case rtc::PeerConnection::IceState::Closed: return "Closed";
    }
    return "Unknown";
}

const char* gatheringStateName(rtc::PeerConnection::GatheringState state) {
    switch (state) {
        case rtc::PeerConnection::GatheringState::New: return "New";
        case rtc::PeerConnection::GatheringState::InProgress: return "InProgress";
        case rtc::PeerConnection::GatheringState::Complete: return "Complete";
    }
    return "Unknown";
}

// Tracks outgoing RTP packet sizes and incoming RTCP NACKs for diagnostics.
class DiagPacketMonitor : public rtc::MediaHandler {
public:
    DiagPacketMonitor(std::atomic<uint64_t>& rtpSent, std::atomic<uint64_t>& maxRtpBytes,
                      std::atomic<uint64_t>& nackRecv)
        : m_rtpSent(rtpSent), m_maxRtpBytes(maxRtpBytes), m_nackRecv(nackRecv) {}

    void outgoing(rtc::message_vector& messages, const rtc::message_callback&) override {
        for (const auto& message : messages) {
            if (!message || message->type == rtc::Message::Control) continue;
            m_rtpSent.fetch_add(1, std::memory_order_relaxed);
            const uint64_t sz = static_cast<uint64_t>(message->size());
            uint64_t cur = m_maxRtpBytes.load(std::memory_order_relaxed);
            while (sz > cur &&
                   !m_maxRtpBytes.compare_exchange_weak(cur, sz, std::memory_order_relaxed)) {
            }
        }
    }

    void incoming(rtc::message_vector& messages, const rtc::message_callback&) override {
        for (const auto& message : messages) {
            if (!message || message->type != rtc::Message::Control) continue;
            const size_t total = message->size();
            size_t offset = 0;
            while (offset + sizeof(rtc::RtcpHeader) <= total) {
                rtc::RtcpHeader header;
                std::memcpy(&header, message->data() + offset, sizeof(header));
                const size_t len = header.lengthInBytes();
                if (header.payloadType() == 205 && header.reportCount() == 1) {
                    m_nackRecv.fetch_add(1, std::memory_order_relaxed);
                }
                if (len == 0 || offset + len > total) break;
                offset += len;
            }
        }
    }

private:
    std::atomic<uint64_t>& m_rtpSent;
    std::atomic<uint64_t>& m_maxRtpBytes;
    std::atomic<uint64_t>& m_nackRecv;
};

} // namespace

RtcSession::RtcSession(std::string clientId, std::vector<IceServerConfig> iceServers,
                       Callbacks callbacks, bool verbose)
    : m_clientId(std::move(clientId)), m_iceServers(std::move(iceServers)),
      m_callbacks(std::move(callbacks)), m_verbose(verbose) {}

RtcSession::~RtcSession() {
    m_closing.store(true);
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        pc = m_pc;
    }
    if (pc) {
        try {
            pc->close();
        } catch (...) {
        }
    }
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        m_fileOpen.store(false, std::memory_order_relaxed);
        m_mouseOpen.store(false, std::memory_order_relaxed);
        m_mouseChannel.reset();
        m_controlChannel.reset();
        m_fileChannel.reset();
        m_videoTrack.reset();
        m_rtpConfig.reset();
        m_srReporter.reset();
        m_lastSrTime = {};
        m_pc.reset();
    }
    pc.reset();
}

void RtcSession::emitDiag(const std::string& line) {
    if (m_callbacks.onDiag) {
        m_callbacks.onDiag(line);
    }
}

RtcSessionStats RtcSession::takeStats() {
    RtcSessionStats stats;
    stats.pli = m_statPli.exchange(0, std::memory_order_relaxed);
    stats.kfCmd = m_statKfCmd.exchange(0, std::memory_order_relaxed);
    stats.inputRecv = m_statInputRecv.exchange(0, std::memory_order_relaxed);
    stats.backpressureDrops = m_statBackpressureDrops.exchange(0, std::memory_order_relaxed);
    stats.nackRecv = m_statNackRecv.exchange(0, std::memory_order_relaxed);
    stats.rtpSent = m_statRtpSent.exchange(0, std::memory_order_relaxed);
    stats.maxRtpBytes = m_statMaxRtpBytes.exchange(0, std::memory_order_relaxed);
    return stats;
}

bool RtcSession::start() {
    if (m_pc) return true;

    try {
        rtc::Configuration config;
        // Keep DTLS/SCTP packets strictly below the 1280-byte Tailscale/IPv6 MTU.
        config.mtu = 1200;
        // We add the video track and both DataChannels first, then send a single offer.
        config.disableAutoNegotiation = true;
        for (const auto& entry : m_iceServers) {
            if (entry.url.empty()) continue;
            try {
                rtc::IceServer srv(entry.url);
                if (!entry.username.empty()) srv.username = entry.username;
                if (!entry.credential.empty()) srv.password = entry.credential;
                config.iceServers.push_back(std::move(srv));
            } catch (const std::exception&) {
                // Ignore malformed ICE URL so one bad entry cannot break session start.
            }
        }

        auto pc = std::make_shared<rtc::PeerConnection>(config);
        std::weak_ptr<rtc::PeerConnection> weakPc = pc;

        auto logSelectedPair = [this, weakPc]() {
            if (m_closing.load()) return;
            auto locked = weakPc.lock();
            if (!locked) return;
            try {
                rtc::Candidate local;
                rtc::Candidate remote;
                if (locked->getSelectedCandidatePair(&local, &remote)) {
                    emitDiag("SelectedPair local=" + local.candidate() +
                             " remote=" + remote.candidate() + " client=" + m_clientId);
                } else {
                    emitDiag("SelectedPair none client=" + m_clientId);
                }
            } catch (...) {
            }
        };

        pc->onStateChange([this, logSelectedPair](rtc::PeerConnection::State state) {
            const bool terminal = state == rtc::PeerConnection::State::Closed ||
                                  state == rtc::PeerConnection::State::Failed;
            if (m_verbose || terminal) {
                std::fprintf(stdout, "[rtc %s] PeerConnection state=%s\n", m_clientId.c_str(),
                             stateName(state));
                std::fflush(stdout);
            }
            emitDiag("PeerConnection state=" + std::string(stateName(state)) + " client=" +
                     m_clientId);
            if (state == rtc::PeerConnection::State::Connected) logSelectedPair();
            if (m_closing.load()) return;
            if (terminal) {
                m_videoOpen.store(false);
                m_mouseOpen.store(false, std::memory_order_relaxed);
                m_controlOpen.store(false);
                m_fileOpen.store(false);
                const bool wasClosed = m_closed.exchange(true);
                if (!wasClosed && m_callbacks.onClosed) {
                    m_callbacks.onClosed();
                }
            }
        });

        pc->onGatheringStateChange([this](rtc::PeerConnection::GatheringState state) {
            if (m_verbose) {
                std::fprintf(stdout, "[rtc %s] GatheringState=%s\n", m_clientId.c_str(),
                             gatheringStateName(state));
                std::fflush(stdout);
            }
        });

        pc->onIceStateChange([this, logSelectedPair](rtc::PeerConnection::IceState state) {
            if (m_verbose || state == rtc::PeerConnection::IceState::Failed) {
                std::fprintf(stdout, "[rtc %s] IceState=%s\n", m_clientId.c_str(),
                             iceStateName(state));
                std::fflush(stdout);
            }
            emitDiag("IceState=" + std::string(iceStateName(state)) + " client=" + m_clientId);
            if (state == rtc::PeerConnection::IceState::Connected ||
                state == rtc::PeerConnection::IceState::Completed) {
                logSelectedPair();
            }
        });

        pc->onLocalDescription([this](rtc::Description desc) {
            if (m_closing.load()) return;
            if (desc.type() == rtc::Description::Type::Offer) {
                if (m_callbacks.onLocalOffer) {
                    m_callbacks.onLocalOffer(std::string(desc));
                }
            }
        });

        pc->onLocalCandidate([this](rtc::Candidate cand) {
            if (m_closing.load()) return;
            if (m_callbacks.onLocalCandidate) {
                m_callbacks.onLocalCandidate(cand.candidate(), cand.mid());
            }
        });

        pc->onDataChannel([](std::shared_ptr<rtc::DataChannel> dc) {
            // The host creates both DataChannels; close any unexpected client-created ones.
            if (dc) {
                try {
                    dc->close();
                } catch (...) {
                }
            }
        });

        // Sendonly H.264 video track, PT 96, clock 90000.
        rtc::Description::Video media("video", rtc::Description::Direction::SendOnly);
        media.addH264Codec(96, kH264Fmtp);

        const uint32_t ssrc = static_cast<uint32_t>(std::random_device{}());
        const std::string cname = "campusdesk-" + m_clientId;
        media.addSSRC(ssrc, cname);

        auto videoTrack = pc->addTrack(media);

        auto rtpConfig = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, cname, 96, 90000);
        auto packetizer = std::make_shared<rtc::H264RtpPacketizer>(
            rtc::NalUnit::Separator::StartSequence, rtpConfig, kMaxH264FragmentSize);
        auto srReporter = std::make_shared<rtc::RtcpSrReporter>(rtpConfig);
        packetizer->addToChain(srReporter);
        auto nackResponder = std::make_shared<rtc::RtcpNackResponder>(2048);
        packetizer->addToChain(nackResponder);
        auto pliHandler = std::make_shared<rtc::PliHandler>([this]() {
            m_statPli.fetch_add(1, std::memory_order_relaxed);
            emitDiag("PLI received client=" + m_clientId);
            if (m_closing.load()) return;
            if (m_verbose) {
                std::fprintf(stdout, "[rtc] client %s PLI keyframe requested\n",
                             m_clientId.c_str());
                std::fflush(stdout);
            }
            if (m_callbacks.onKeyframeRequest) {
                m_callbacks.onKeyframeRequest();
            }
        });
        packetizer->addToChain(pliHandler);
        auto diagMonitor = std::make_shared<DiagPacketMonitor>(
            m_statRtpSent, m_statMaxRtpBytes, m_statNackRecv);
        packetizer->addToChain(diagMonitor);

        videoTrack->setMediaHandler(packetizer);
        videoTrack->onOpen([this]() {
            emitDiag("videoTrack open client=" + m_clientId);
            if (m_closing.load()) return;
            m_videoOpen.store(true);
            if (m_callbacks.onVideoOpen) {
                m_callbacks.onVideoOpen();
            }
        });
        videoTrack->onClosed([this]() {
            emitDiag("videoTrack closed client=" + m_clientId);
            const bool wasOpen = m_videoOpen.exchange(false);
            if (wasOpen && !m_closing.load() && m_callbacks.onVideoClosed) {
                m_callbacks.onVideoClosed();
            }
        });
        videoTrack->onError([this](std::string err) {
            emitDiag("videoTrack error: " + err + " client=" + m_clientId);
            m_videoOpen.store(false);
        });

        // DataChannel 1: mouse-move (unreliable, unordered).
        rtc::DataChannelInit mouseInit;
        mouseInit.reliability.unordered = true;
        mouseInit.reliability.maxRetransmits = 0u;
        auto mouseChannel = pc->createDataChannel("mouse-move", mouseInit);
        mouseChannel->onOpen([this]() {
            if (m_closing.load()) return;
            m_mouseOpen.store(true, std::memory_order_relaxed);
        });
        mouseChannel->onClosed([this]() {
            m_mouseOpen.store(false, std::memory_order_relaxed);
        });
        mouseChannel->onError([this](std::string) {
            m_mouseOpen.store(false, std::memory_order_relaxed);
        });
        mouseChannel->onMessage([this](rtc::message_variant data) {
            if (m_closing.load()) return;
            if (std::holds_alternative<std::string>(data)) {
                handleMessage(std::get<std::string>(data));
            }
        });

        // DataChannel 2: control (reliable, ordered).
        rtc::DataChannelInit controlInit;
        controlInit.reliability.unordered = false;
        auto controlChannel = pc->createDataChannel("control", controlInit);
        controlChannel->onOpen([this]() {
            if (m_closing.load()) return;
            m_controlOpen.store(true);
            sendMetaIfReady();
        });
        controlChannel->onClosed([this]() {
            m_controlOpen.store(false);
        });
        controlChannel->onError([this](std::string) {});
        controlChannel->onMessage([this](rtc::message_variant data) {
            if (m_closing.load()) return;
            if (std::holds_alternative<std::string>(data)) {
                handleMessage(std::get<std::string>(data));
            }
        });

        // DataChannel 3: file-transfer (reliable, ordered).
        rtc::DataChannelInit fileInit;
        fileInit.reliability.unordered = false;
        auto fileChannel = pc->createDataChannel("file-transfer", fileInit);
        fileChannel->onOpen([this]() {
            if (m_closing.load()) return;
            m_fileOpen.store(true, std::memory_order_relaxed);
            if (m_callbacks.onFileOpen) {
                m_callbacks.onFileOpen();
            }
        });
        fileChannel->onClosed([this]() {
            m_fileOpen.store(false, std::memory_order_relaxed);
            if (m_callbacks.onFileClosed) {
                m_callbacks.onFileClosed();
            }
        });
        fileChannel->onError([this](std::string) {
            m_fileOpen.store(false, std::memory_order_relaxed);
        });
        fileChannel->onMessage([this](rtc::message_variant data) {
            if (m_closing.load()) return;
            if (std::holds_alternative<std::string>(data)) {
                if (m_callbacks.onFileText) {
                    m_callbacks.onFileText(std::get<std::string>(data));
                }
            } else if (std::holds_alternative<rtc::binary>(data)) {
                const auto& bin = std::get<rtc::binary>(data);
                if (m_callbacks.onFileBinary) {
                    m_callbacks.onFileBinary(reinterpret_cast<const uint8_t*>(bin.data()),
                                             bin.size());
                }
            }
        });

        {
            std::lock_guard<std::mutex> lk(m_channelMutex);
            m_pc = pc;
            m_videoTrack = videoTrack;
            m_mouseChannel = mouseChannel;
            m_controlChannel = controlChannel;
            m_fileChannel = fileChannel;
            m_rtpConfig = rtpConfig;
            m_srReporter = srReporter;
            m_lastSrTime = {};
        }

        pc->setLocalDescription(rtc::Description::Type::Offer);
        return true;
    } catch (const std::exception&) {
        m_closed.store(true);
        return false;
    } catch (...) {
        m_closed.store(true);
        return false;
    }
}

void RtcSession::setRemoteAnswer(const std::string& sdp) {
    if (m_closing.load() || sdp.empty()) return;
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        pc = m_pc;
    }
    if (!pc) return;
    try {
        pc->setRemoteDescription(rtc::Description(sdp, rtc::Description::Type::Answer));
    } catch (const std::exception&) {
    } catch (...) {
    }
}

void RtcSession::addRemoteCandidate(const std::string& candidate, const std::string& mid) {
    if (m_closing.load() || candidate.empty()) return;
    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        pc = m_pc;
    }
    if (!pc) return;
    try {
        pc->addRemoteCandidate(rtc::Candidate(candidate, mid));
    } catch (const std::exception&) {
    } catch (...) {
    }
}

bool RtcSession::isCongested() const {
    std::shared_ptr<rtc::Track> track;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        track = m_videoTrack;
    }
    if (!track) return false;
    try {
        return track->bufferedAmount() > kBackpressureBytes;
    } catch (...) {
        return false;
    }
}

bool RtcSession::sendVideoFrame(const uint8_t* data, size_t size, uint32_t ts90k) {
    if (!data || size == 0 || !m_videoOpen.load(std::memory_order_relaxed)) return false;
    if (m_closing.load()) return false;

    std::shared_ptr<rtc::Track> track;
    std::shared_ptr<rtc::RtpPacketizationConfig> rtpConfig;
    std::shared_ptr<rtc::RtcpSrReporter> srReporter;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        track = m_videoTrack;
        rtpConfig = m_rtpConfig;
        srReporter = m_srReporter;
    }
    if (!track || !rtpConfig || !track->isOpen()) return false;

    // Backpressure: drop non-keyframes when the send buffer is backed up so
    // queued latency never snowballs. Keyframes may be large; let them through.
    try {
        if (track->bufferedAmount() > kBackpressureBytes && !looksLikeKeyframe(data, size)) {
            m_statBackpressureDrops.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    } catch (...) {
    }

    try {
        rtpConfig->timestamp = ts90k;
        if (srReporter) {
            const auto now = std::chrono::steady_clock::now();
            bool needsSr = false;
            {
                std::lock_guard<std::mutex> lk(m_channelMutex);
                if (m_lastSrTime == std::chrono::steady_clock::time_point{} ||
                    now - m_lastSrTime >= std::chrono::seconds(1)) {
                    m_lastSrTime = now;
                    needsSr = true;
                }
            }
            if (needsSr) {
                srReporter->setNeedsToReport();
            }
        }
        // No pacing handler: every fragment fits a single UDP datagram, so
        // sending directly avoids timer-jitter queue growth and RTCP SR skew.
        return track->send(reinterpret_cast<const rtc::byte*>(data), size);
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

bool RtcSession::sendControlJson(const std::string& payload) {
    if (m_closing.load()) return false;
    std::shared_ptr<rtc::DataChannel> control;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        control = m_controlChannel;
    }
    if (!control || !control->isOpen()) return false;
    try {
        // libdatachannel's DataChannel::send returns false when the message is
        // queued in SctpTransport::mSendQueue (not an error); real errors throw.
        (void)control->send(payload);
        return true;
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

bool RtcSession::sendCursorPos(double x, double y, bool inside) {
    if (m_closing.load() || !isMouseOpen()) return false;
    std::shared_ptr<rtc::DataChannel> ch;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        ch = m_mouseChannel;
    }
    if (!ch || !ch->isOpen()) return false;
    try {
        if (ch->bufferedAmount() > 4096) return false;
    } catch (...) {
        return false;
    }
    x = std::round(std::clamp(x, 0.0, 1.0) * 10000.0) / 10000.0;
    y = std::round(std::clamp(y, 0.0, 1.0) * 10000.0) / 10000.0;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "{\"t\":\"cur\",\"x\":%.4f,\"y\":%.4f,\"in\":%s}", x, y,
                  inside ? "true" : "false");
    try {
        return ch->send(std::string(buf));
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

bool RtcSession::sendClipboard(const std::string& text) {
    nlohmann::json j;
    j["t"] = "clip";
    j["text"] = text;
    return sendControlJson(dumpJson(j));
}

bool RtcSession::isFileOpen() const {
    return m_fileOpen.load(std::memory_order_relaxed);
}

bool RtcSession::sendFileText(const std::string& payload) {
    if (m_closing.load()) return false;
    std::shared_ptr<rtc::DataChannel> file;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        file = m_fileChannel;
    }
    if (!file || !file->isOpen()) return false;
    try {
        // Return true even when libdatachannel queues the message into mSendQueue;
        // FileTransferManager enforces backpressure via fileBufferedAmount().
        (void)file->send(payload);
        return true;
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

bool RtcSession::sendFileBinary(const uint8_t* data, size_t size) {
    if (!data || size == 0 || m_closing.load()) return false;
    std::shared_ptr<rtc::DataChannel> file;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        file = m_fileChannel;
    }
    if (!file || !file->isOpen()) return false;
    try {
        // SctpTransport::send returns false when a chunk is queued into mSendQueue
        // instead of sent synchronously; real failures throw std::exception.
        (void)file->send(reinterpret_cast<const rtc::byte*>(data), size);
        return true;
    } catch (const std::exception&) {
        return false;
    } catch (...) {
        return false;
    }
}

size_t RtcSession::fileBufferedAmount() const {
    std::shared_ptr<rtc::DataChannel> file;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        file = m_fileChannel;
    }
    if (!file) return 0;
    try {
        return file->bufferedAmount();
    } catch (const std::exception&) {
        return 0;
    } catch (...) {
        return 0;
    }
}

void RtcSession::setMeta(int width, int height, int monitorId,
                         const std::vector<MonitorMeta>& monitors) {
    {
        std::lock_guard<std::mutex> lk(m_metaMutex);
        m_metaW = width;
        m_metaH = height;
        m_metaMonitor = monitorId;
        m_metaMonitors = monitors;
    }
    sendMetaIfReady();
}

void RtcSession::sendMetaIfReady() {
    int w = 0;
    int h = 0;
    int monitor = 0;
    std::vector<MonitorMeta> monitors;
    {
        std::lock_guard<std::mutex> lk(m_metaMutex);
        w = m_metaW;
        h = m_metaH;
        monitor = m_metaMonitor;
        monitors = m_metaMonitors;
    }
    if (w <= 0 || h <= 0) return;
    nlohmann::json j;
    j["t"] = "meta";
    j["w"] = w;
    j["h"] = h;
    j["monitor"] = monitor;
    j["monitors"] = nlohmann::json::array();
    for (const auto& m : monitors) {
        j["monitors"].push_back(
            {{"id", m.id}, {"w", m.w}, {"h", m.h}, {"primary", m.primary}});
    }
    sendControlJson(dumpJson(j));
}

void RtcSession::handleMessage(const std::string& text) {
    auto j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return;

    const std::string t = j.value("t", std::string());

    if (t == "mm") {
        m_statInputRecv.fetch_add(1, std::memory_order_relaxed);
        if (!j.contains("x") || !j.contains("y") || !j["x"].is_number() || !j["y"].is_number()) {
            return;
        }
        if (m_callbacks.onMouseMove) {
            m_callbacks.onMouseMove(getDouble(j, "x", 0.0), getDouble(j, "y", 0.0));
        }
    } else if (t == "mr") {
        m_statInputRecv.fetch_add(1, std::memory_order_relaxed);
        if (!j.contains("dx") || !j.contains("dy")) return;
        if (m_callbacks.onMouseRelative) {
            const int dx = static_cast<int>(std::lround(getDouble(j, "dx", 0.0)));
            const int dy = static_cast<int>(std::lround(getDouble(j, "dy", 0.0)));
            m_callbacks.onMouseRelative(dx, dy);
        }
    } else if (t == "mb") {
        m_statInputRecv.fetch_add(1, std::memory_order_relaxed);
        const int button = getInt(j, "b", -1);
        if (button < 0 || button > 2) return;
        const bool down = getBool(j, "d", false);
        std::optional<double> x;
        std::optional<double> y;
        if (j.contains("x") && j.contains("y") && j["x"].is_number() && j["y"].is_number()) {
            x = getDouble(j, "x", 0.0);
            y = getDouble(j, "y", 0.0);
        }
        if (m_callbacks.onMouseButton) {
            m_callbacks.onMouseButton(button, down, x, y);
        }
    } else if (t == "mw") {
        m_statInputRecv.fetch_add(1, std::memory_order_relaxed);
        const int dx = static_cast<int>(std::lround(getDouble(j, "dx", 0.0)));
        const int dy = static_cast<int>(std::lround(getDouble(j, "dy", 0.0)));
        if (m_callbacks.onMouseWheel) {
            m_callbacks.onMouseWheel(dx, dy);
        }
    } else if (t == "kb") {
        m_statInputRecv.fetch_add(1, std::memory_order_relaxed);
        const std::string code = j.value("code", std::string());
        const int vk = getInt(j, "vk", 0);
        const bool down = getBool(j, "d", false);
        if (m_callbacks.onKey) {
            m_callbacks.onKey(code, vk, down);
        }
    } else if (t == "text") {
        m_statInputRecv.fetch_add(1, std::memory_order_relaxed);
        if (j.contains("s") && j["s"].is_string()) {
            if (m_callbacks.onText) {
                m_callbacks.onText(j["s"].get<std::string>());
            }
        }
    } else if (t == "reset") {
        m_statInputRecv.fetch_add(1, std::memory_order_relaxed);
        if (m_callbacks.onReset) {
            m_callbacks.onReset();
        }
    } else if (t == "clip") {
        if (j.contains("text") && j["text"].is_string()) {
            if (m_callbacks.onClipboard) {
                m_callbacks.onClipboard(j["text"].get<std::string>());
            }
            const std::string clipId = j.value("id", std::string());
            if (!clipId.empty()) {
                nlohmann::json ack;
                ack["t"] = "clip_ack";
                ack["id"] = clipId;
                ack["ok"] = true;
                sendControlJson(dumpJson(ack));
            }
        }
    } else if (t == "kf") {
        m_statKfCmd.fetch_add(1, std::memory_order_relaxed);
        emitDiag("kf cmd received client=" + m_clientId);
        if (m_callbacks.onKeyframeRequest) {
            m_callbacks.onKeyframeRequest();
        }
    } else if (t == "mon") {
        const int id = getInt(j, "id", -1);
        if (id >= 0 && m_callbacks.onSwitchMonitor) {
            m_callbacks.onSwitchMonitor(id);
        }
    } else if (t == "ping") {
        const uint64_t ts = getU64(j, "ts", 0);
        if (m_callbacks.onPing) {
            const std::string pong = m_callbacks.onPing(ts);
            if (!pong.empty()) {
                sendControlJson(pong);
            }
        }
    }
}

void RtcSession::close() {
    if (m_closing.exchange(true)) {
        m_closed.store(true);
        return;
    }
    m_videoOpen.store(false);
    m_mouseOpen.store(false, std::memory_order_relaxed);
    m_controlOpen.store(false);
    m_fileOpen.store(false);
    m_closed.store(true);

    std::shared_ptr<rtc::PeerConnection> pc;
    {
        std::lock_guard<std::mutex> lk(m_channelMutex);
        pc = m_pc;
    }
    if (pc) {
        try {
            pc->close();
        } catch (...) {
        }
    }
}
