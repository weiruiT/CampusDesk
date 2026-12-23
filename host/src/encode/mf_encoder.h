#pragma once

#include <windows.h>
#include <codecapi.h>
#include <icodecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

struct EncodedFrame {
    std::vector<uint8_t> data; // Annex-B, keyframes start with SPS+PPS+IDR
    bool keyframe = false;
    uint32_t timestamp90k = 0;
    int width = 0;
    int height = 0;
};

class MfEncoder {
public:
    struct Config {
        enum class RateControl { PeakVbr, Cbr };
        int width = 1920;
        int height = 1080;
        int fps = 60;
        int bitrateKbps = 12000;
        RateControl rateControl = RateControl::PeakVbr;
        int maxQp = 24;   // 0 disables explicit MaxQP cap (used by balanced/CBR mode)
        int quality = 90; // 1..100 quality target for PeakVbr mode
    };

    MfEncoder();
    ~MfEncoder();
    MfEncoder(const MfEncoder&) = delete;
    MfEncoder& operator=(const MfEncoder&) = delete;

    bool init(const Config& cfg, std::string* error = nullptr);
    void shutdown();

    // Converts BGRA -> NV12 and feeds one frame to the encoder.
    // Returns true when an encoded frame was produced (out.data non-empty).
    bool encode(const uint8_t* bgra, int width, int height, int stride, bool forceKeyframe,
                EncodedFrame& out, std::string* error = nullptr);

    // Thread-safe: requests an IDR keyframe on the next encode() call.
    void requestKeyframe() { m_keyframeRequested.store(true, std::memory_order_relaxed); }

    const std::string& encoderName() const { return m_encoderName; }
    bool isHardware() const { return m_isHardware; }
    bool isAsync() const { return m_isAsync; }
    int width() const { return m_width; }   // encoder (even) width
    int height() const { return m_height; } // encoder (even) height
    int fps() const { return m_fps; }
    int bitrateKbps() const { return m_bitrateKbps; }
    bool hasSequenceParams() const { return !m_sps.empty() && !m_pps.empty(); }

    double lastConvertMs() const { return m_lastConvertMs; }
    double lastEncodeMs() const { return m_lastEncodeMs; }

private:
    struct Candidate {
        Microsoft::WRL::ComPtr<IMFActivate> activate;
        std::wstring friendlyName;
        bool hardware = false;
    };

    bool tryInitMft(Microsoft::WRL::ComPtr<IMFActivate> activate, const std::wstring& friendly,
                    bool hardware, const Config& cfg, std::string* error);
    bool configureTypes(const Config& cfg, std::string* error);
    void configureCodecApi(const Config& cfg);
    void refreshSequenceHeaderFromOutputType();
    void queryOutputInfo();
    void clearMft();

    bool drainOutput(EncodedFrame& out, bool& gotOutput, std::string* error);
    bool pollEvent(EncodedFrame& out, bool& gotOutput, std::string* error);
    bool waitForNeedInput(int timeoutMs, std::string* error);
    bool waitForOutput(int timeoutMs, EncodedFrame& out, std::string* error);
    bool renegotiateOutputType();
    bool ensureOutputSample(size_t minCapacity);

    void buildOutputFrame(const uint8_t* data, size_t size, bool syncPointFlag, bool forceKeyframe,
                          EncodedFrame& out);

    Microsoft::WRL::ComPtr<IMFTransform> m_mft;
    Microsoft::WRL::ComPtr<IMFActivate> m_activate;
    Microsoft::WRL::ComPtr<ICodecAPI> m_codecApi;
    Microsoft::WRL::ComPtr<IMFMediaEventGenerator> m_eventGen;

    Microsoft::WRL::ComPtr<IMFMediaBuffer> m_outBuffer;
    Microsoft::WRL::ComPtr<IMFSample> m_outSample;
    size_t m_outCapacity = 0;
    bool m_mftProvidesSamples = false;

    std::string m_encoderName;
    bool m_isHardware = false;
    bool m_isAsync = false;
    bool m_mfStarted = false;
    bool m_needInputPending = false;
    bool m_forceKeyframePending = false;
    bool m_firstFrame = true;

    int m_width = 0;
    int m_height = 0;
    int m_fps = 60;
    int m_bitrateKbps = 6000;

    uint64_t m_frameIndex = 0;
    std::atomic<bool> m_keyframeRequested{false};
    double m_lastConvertMs = 0.0;
    double m_lastEncodeMs = 0.0;

    std::vector<uint8_t> m_sps; // Annex-B, with 4-byte start code
    std::vector<uint8_t> m_pps; // Annex-B, with 4-byte start code
};
