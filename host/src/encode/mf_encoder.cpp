#include "encode/mf_encoder.h"

#include <emmintrin.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace {

bool mfDebugEnabled() {
    static const bool enabled = []() {
        char* value = nullptr;
        size_t len = 0;
        if (_dupenv_s(&value, &len, "CAMPUSDESK_MF_DEBUG") == 0 && value) {
            const bool on = value[0] != '\0' && value[0] != '0';
            std::free(value);
            return on;
        }
        return false;
    }();
    return enabled;
}

#define MF_DEBUG(...)                             \
    do {                                          \
        if (mfDebugEnabled()) {                   \
            std::fprintf(stderr, "[mf] " __VA_ARGS__); \
            std::fprintf(stderr, "\n");           \
            std::fflush(stderr);                  \
        }                                         \
    } while (0)

std::string hresultToString(const char* what, HRESULT hr) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08lX)", what, static_cast<unsigned long>(hr));
    return buf;
}

std::wstring toLowerWide(std::wstring s) {
    for (auto& c : s) {
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
    }
    return s;
}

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

VARIANT makeVariantBool(BOOL value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_BOOL;
    v.boolVal = value ? VARIANT_TRUE : VARIANT_FALSE;
    return v;
}

VARIANT makeVariantUI4(ULONG value) {
    VARIANT v;
    VariantInit(&v);
    v.vt = VT_UI4;
    v.ulVal = value;
    return v;
}

HRESULT setCodecValue(ICodecAPI* api, const GUID& key, VARIANT value) {
    if (!api) {
        VariantClear(&value);
        return E_POINTER;
    }
    const HRESULT hr = api->SetValue(&key, &value);
    VariantClear(&value);
    return hr;
}

struct NalUnit {
    uint8_t type = 0;
    std::vector<uint8_t> bytes; // includes 4-byte Annex-B start code
};

uint32_t readBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

void appendStartCode(std::vector<uint8_t>& dst) {
    dst.push_back(0);
    dst.push_back(0);
    dst.push_back(0);
    dst.push_back(1);
}

// Splits a byte stream into NAL units. Handles both Annex-B start codes and
// 4-byte AVCC length prefixes. Each returned NAL is normalized to a 4-byte
// Annex-B start code with trailing zero bytes trimmed.
std::vector<NalUnit> parseNalUnits(const uint8_t* data, size_t size) {
    std::vector<NalUnit> nals;
    if (!data || size < 4) return nals;

    bool annexB = false;
    // Look for a start code near the beginning (allow a few leading zero bytes).
    for (size_t i = 0; i + 3 < std::min<size_t>(size, 16); ++i) {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            annexB = true;
            break;
        }
    }

    if (annexB) {
        // Find all 00 00 01 positions.
        std::vector<size_t> starts;
        for (size_t i = 0; i + 2 < size; ++i) {
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                starts.push_back(i + 3);
                i += 2;
            }
        }
        for (size_t n = 0; n < starts.size(); ++n) {
            size_t begin = starts[n];
            size_t end = (n + 1 < starts.size()) ? starts[n + 1] - 3 : size;
            // Remove the leading zero of the next 4-byte start code and any
            // trailing_zero_8bits.
            while (end > begin && data[end - 1] == 0) --end;
            if (end <= begin) continue;
            NalUnit nal;
            nal.type = static_cast<uint8_t>(data[begin] & 0x1F);
            appendStartCode(nal.bytes);
            nal.bytes.insert(nal.bytes.end(), data + begin, data + end);
            nals.push_back(std::move(nal));
        }
        return nals;
    }

    // AVCC: sequence of [4-byte big-endian length][NAL bytes].
    size_t offset = 0;
    while (offset + 4 <= size) {
        uint32_t len = readBE32(data + offset);
        if (len == 0 || offset + 4 + len > size) {
            nals.clear();
            break;
        }
        const uint8_t* nalData = data + offset + 4;
        NalUnit nal;
        nal.type = static_cast<uint8_t>(nalData[0] & 0x1F);
        appendStartCode(nal.bytes);
        nal.bytes.insert(nal.bytes.end(), nalData, nalData + len);
        nals.push_back(std::move(nal));
        offset += 4 + len;
    }
    if (nals.empty()) {
        // Last-resort fallback: treat the whole payload as a single NAL unit.
        NalUnit nal;
        nal.type = static_cast<uint8_t>(data[0] & 0x1F);
        appendStartCode(nal.bytes);
        nal.bytes.insert(nal.bytes.end(), data, data + size);
        nals.push_back(std::move(nal));
    }
    return nals;
}

inline uint8_t clampU8(int v, int lo, int hi) {
    return static_cast<uint8_t>(v < lo ? lo : (v > hi ? hi : v));
}

// Fast BT.709 limited-range BGRA -> NV12 conversion.
// SSE2 path processes 8 columns x 2 rows (16 pixels) per iteration; a scalar
// tail handles any width not divisible by 8.
void bgraToNv12(const uint8_t* src, int srcStride, int width, int height, uint8_t* dstY,
                uint8_t* dstUV) {
    const __m128i maskFF = _mm_set1_epi32(0x000000FF);
    const __m128i c47 = _mm_set1_epi16(47);
    const __m128i c157 = _mm_set1_epi16(157);
    const __m128i c16 = _mm_set1_epi16(16);
    const __m128i cOne = _mm_set1_epi16(1);
    const __m128i cZero = _mm_setzero_si128();
    const __m128i yMin = _mm_set1_epi16(16);
    const __m128i yMax = _mm_set1_epi16(235);
    const __m128i uvMin = _mm_set1_epi16(16);
    const __m128i uvMax = _mm_set1_epi16(240);
    const __m128i biasUV = _mm_set1_epi32(512);
    const __m128i roundUV = _mm_set1_epi32(128);
    // Signed 16-bit coefficient pairs packed into 32-bit lanes for PMADDWD.
    const __m128i cU_rg = _mm_set1_epi32(static_cast<int>(0x0000FFE6u | (0x0000FFA9u << 16))); // -26,-87
    const __m128i cV_rg = _mm_set1_epi32(static_cast<int>(0x00000070u | (0x0000FF9Bu << 16))); // 112,-101
    const __m128i cU_b = _mm_set1_epi32(112);
    const __m128i cV_b = _mm_set1_epi32(static_cast<int>(0x0000FFF5u)); // -11

    for (int y = 0; y < height; y += 2) {
        const uint8_t* row0 = src + static_cast<size_t>(y) * static_cast<size_t>(srcStride);
        const uint8_t* row1 = row0 + srcStride;
        uint8_t* yRow0 = dstY + static_cast<size_t>(y) * static_cast<size_t>(width);
        uint8_t* yRow1 = yRow0 + width;
        uint8_t* uvRow = dstUV + static_cast<size_t>(y / 2) * static_cast<size_t>(width);

        int x = 0;
        for (; x + 8 <= width; x += 8) {
            const size_t inOff = static_cast<size_t>(x) * 4;
            const __m128i p0a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + inOff));
            const __m128i p0b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row0 + inOff + 16));
            const __m128i p1a = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + inOff));
            const __m128i p1b = _mm_loadu_si128(reinterpret_cast<const __m128i*>(row1 + inOff + 16));

            // Deinterleave BGRA into 8x16-bit B/G/R lanes per row.
            const __m128i B0 = _mm_packs_epi32(_mm_and_si128(p0a, maskFF),
                                               _mm_and_si128(p0b, maskFF));
            const __m128i G0 = _mm_packs_epi32(
                _mm_and_si128(_mm_srli_epi32(p0a, 8), maskFF),
                _mm_and_si128(_mm_srli_epi32(p0b, 8), maskFF));
            const __m128i R0 = _mm_packs_epi32(
                _mm_and_si128(_mm_srli_epi32(p0a, 16), maskFF),
                _mm_and_si128(_mm_srli_epi32(p0b, 16), maskFF));

            const __m128i B1 = _mm_packs_epi32(_mm_and_si128(p1a, maskFF),
                                               _mm_and_si128(p1b, maskFF));
            const __m128i G1 = _mm_packs_epi32(
                _mm_and_si128(_mm_srli_epi32(p1a, 8), maskFF),
                _mm_and_si128(_mm_srli_epi32(p1b, 8), maskFF));
            const __m128i R1 = _mm_packs_epi32(
                _mm_and_si128(_mm_srli_epi32(p1a, 16), maskFF),
                _mm_and_si128(_mm_srli_epi32(p1b, 16), maskFF));

            // Y = clamp(((47R + 157G + 16B) >> 8) + 16, 16, 235).
            const __m128i ySum0 = _mm_add_epi16(
                _mm_add_epi16(_mm_mullo_epi16(R0, c47), _mm_mullo_epi16(G0, c157)),
                _mm_mullo_epi16(B0, c16));
            const __m128i ySum1 = _mm_add_epi16(
                _mm_add_epi16(_mm_mullo_epi16(R1, c47), _mm_mullo_epi16(G1, c157)),
                _mm_mullo_epi16(B1, c16));

            __m128i y0 = _mm_add_epi16(_mm_srli_epi16(ySum0, 8), c16);
            y0 = _mm_max_epi16(_mm_min_epi16(y0, yMax), yMin);
            __m128i y1 = _mm_add_epi16(_mm_srli_epi16(ySum1, 8), c16);
            y1 = _mm_max_epi16(_mm_min_epi16(y1, yMax), yMin);

            _mm_storel_epi64(reinterpret_cast<__m128i*>(yRow0 + x),
                             _mm_packus_epi16(y0, y0));
            _mm_storel_epi64(reinterpret_cast<__m128i*>(yRow1 + x),
                             _mm_packus_epi16(y1, y1));

            // Horizontal 2-pixel sums then vertical sum => 4x32-bit 2x2 block sums.
            const __m128i rSum = _mm_add_epi32(_mm_madd_epi16(R0, cOne),
                                               _mm_madd_epi16(R1, cOne));
            const __m128i gSum = _mm_add_epi32(_mm_madd_epi16(G0, cOne),
                                               _mm_madd_epi16(G1, cOne));
            const __m128i bSum = _mm_add_epi32(_mm_madd_epi16(B0, cOne),
                                               _mm_madd_epi16(B1, cOne));

            const __m128i r16 = _mm_packs_epi32(rSum, rSum);
            const __m128i g16 = _mm_packs_epi32(gSum, gSum);
            const __m128i b16 = _mm_packs_epi32(bSum, bSum);

            const __m128i rg = _mm_unpacklo_epi16(r16, g16);
            const __m128i bz = _mm_unpacklo_epi16(b16, cZero);

            const __m128i uTerm = _mm_add_epi32(_mm_madd_epi16(rg, cU_rg),
                                                _mm_madd_epi16(bz, cU_b));
            const __m128i vTerm = _mm_add_epi32(_mm_madd_epi16(rg, cV_rg),
                                                _mm_madd_epi16(bz, cV_b));

            const __m128i u32 = _mm_add_epi32(
                _mm_srai_epi32(_mm_add_epi32(uTerm, biasUV), 10), roundUV);
            const __m128i v32 = _mm_add_epi32(
                _mm_srai_epi32(_mm_add_epi32(vTerm, biasUV), 10), roundUV);

            __m128i u16 = _mm_packs_epi32(u32, u32);
            u16 = _mm_max_epi16(_mm_min_epi16(u16, uvMax), uvMin);
            __m128i v16 = _mm_packs_epi32(v32, v32);
            v16 = _mm_max_epi16(_mm_min_epi16(v16, uvMax), uvMin);

            const __m128i uv16 = _mm_unpacklo_epi16(u16, v16);
            _mm_storel_epi64(reinterpret_cast<__m128i*>(uvRow + x),
                             _mm_packus_epi16(uv16, uv16));
        }

        for (; x + 2 <= width; x += 2) {
            const uint8_t* p00 = row0 + static_cast<size_t>(x) * 4;
            const uint8_t* p01 = p00 + 4;
            const uint8_t* p10 = row1 + static_cast<size_t>(x) * 4;
            const uint8_t* p11 = p10 + 4;

            const int b00 = p00[0], g00 = p00[1], r00 = p00[2];
            const int b01 = p01[0], g01 = p01[1], r01 = p01[2];
            const int b10 = p10[0], g10 = p10[1], r10 = p10[2];
            const int b11 = p11[0], g11 = p11[1], r11 = p11[2];

            yRow0[x] = clampU8(((47 * r00 + 157 * g00 + 16 * b00) >> 8) + 16, 16, 235);
            yRow0[x + 1] = clampU8(((47 * r01 + 157 * g01 + 16 * b01) >> 8) + 16, 16, 235);
            yRow1[x] = clampU8(((47 * r10 + 157 * g10 + 16 * b10) >> 8) + 16, 16, 235);
            yRow1[x + 1] = clampU8(((47 * r11 + 157 * g11 + 16 * b11) >> 8) + 16, 16, 235);

            const int rSum = r00 + r01 + r10 + r11;
            const int gSum = g00 + g01 + g10 + g11;
            const int bSum = b00 + b01 + b10 + b11;

            uvRow[x] = clampU8(((-26 * rSum - 87 * gSum + 112 * bSum + 512) >> 10) + 128, 16, 240);
            uvRow[x + 1] =
                clampU8(((112 * rSum - 101 * gSum - 11 * bSum + 512) >> 10) + 128, 16, 240);
        }
    }
}

} // namespace

MfEncoder::MfEncoder() = default;

MfEncoder::~MfEncoder() { shutdown(); }

void MfEncoder::clearMft() {
    m_eventGen.Reset();
    m_codecApi.Reset();
    m_outSample.Reset();
    m_outBuffer.Reset();
    m_outCapacity = 0;
    m_mft.Reset();
    if (m_activate) {
        m_activate->ShutdownObject();
        m_activate.Reset();
    }
    m_needInputPending = false;
    m_forceKeyframePending = false;
    m_isAsync = false;
    m_isHardware = false;
    m_mftProvidesSamples = false;
    m_sps.clear();
    m_pps.clear();
}

void MfEncoder::shutdown() {
    if (m_mft) {
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
        m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
    }
    clearMft();
    if (m_mfStarted) {
        MFShutdown();
        m_mfStarted = false;
    }
    m_encoderName.clear();
    m_firstFrame = true;
    m_frameIndex = 0;
}

bool MfEncoder::init(const Config& cfg, std::string* error) {
    shutdown();

    m_width = std::max(2, cfg.width & ~1);
    m_height = std::max(2, cfg.height & ~1);
    m_fps = std::max(1, cfg.fps);
    m_bitrateKbps = std::max(100, cfg.bitrateKbps);
    m_frameIndex = 0;
    m_firstFrame = true;
    m_keyframeRequested.store(false);

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("MFStartup", hr);
        return false;
    }
    m_mfStarted = true;

    MFT_REGISTER_TYPE_INFO inType = {MFMediaType_Video, MFVideoFormat_NV12};
    MFT_REGISTER_TYPE_INFO outType = {MFMediaType_Video, MFVideoFormat_H264};

    struct EnumPass {
        UINT32 flags;
        bool hardware;
    };
    const EnumPass passes[] = {
        {MFT_ENUM_FLAG_HARDWARE | MFT_ENUM_FLAG_SORTANDFILTER, true},
        {MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_ASYNCMFT | MFT_ENUM_FLAG_LOCALMFT |
             MFT_ENUM_FLAG_TRANSCODE_ONLY | MFT_ENUM_FLAG_SORTANDFILTER,
         false},
    };

    std::string lastError = "no H.264 encoder MFT found";
    bool skipHardware = false;
    {
        char* v = nullptr;
        size_t len = 0;
        if (_dupenv_s(&v, &len, "CAMPUSDESK_SOFTWARE_ONLY") == 0 && v) {
            skipHardware = v[0] != '\0' && v[0] != '0';
            std::free(v);
        }
    }
    for (const auto& pass : passes) {
        if (skipHardware && pass.hardware) continue;
        IMFActivate** activates = nullptr;
        UINT32 count = 0;
        hr = MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, pass.flags, &inType, &outType, &activates, &count);
        if (FAILED(hr)) {
            lastError = hresultToString("MFTEnumEx", hr);
            continue;
        }
        for (UINT32 i = 0; i < count; ++i) {
            Microsoft::WRL::ComPtr<IMFActivate> activate;
            activate.Attach(activates[i]); // take ownership

            std::wstring friendly;
            WCHAR* namePtr = nullptr;
            UINT32 nameLen = 0;
            if (SUCCEEDED(activate->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &namePtr,
                                                       &nameLen)) &&
                namePtr) {
                friendly.assign(namePtr, nameLen);
                CoTaskMemFree(namePtr);
            }

            std::string attemptError;
            if (tryInitMft(activate, friendly, pass.hardware, cfg, &attemptError)) {
                CoTaskMemFree(activates);
                return true;
            }
            lastError = wideToUtf8(friendly) + ": " + attemptError;
            activate->ShutdownObject();
        }
        if (activates) {
            CoTaskMemFree(activates);
        }
    }

    if (error) *error = lastError;
    shutdown();
    return false;
}

bool MfEncoder::tryInitMft(Microsoft::WRL::ComPtr<IMFActivate> activate,
                           const std::wstring& friendly, bool hardware, const Config& cfg,
                           std::string* error) {
    m_mft.Reset();
    m_codecApi.Reset();
    m_eventGen.Reset();
    m_outSample.Reset();
    m_outBuffer.Reset();
    m_outCapacity = 0;
    m_needInputPending = false;
    m_forceKeyframePending = false;
    m_sps.clear();
    m_pps.clear();
    m_mftProvidesSamples = false;

    HRESULT hr = activate->ActivateObject(IID_PPV_ARGS(&m_mft));
    if (FAILED(hr)) {
        if (error) *error = hresultToString("ActivateObject", hr);
        return false;
    }
    m_activate = activate;

    // Unlock asynchronous MFTs before configuring them.
    Microsoft::WRL::ComPtr<IMFAttributes> attrs;
    bool async = false;
    if (SUCCEEDED(m_mft->GetAttributes(&attrs)) && attrs) {
        UINT32 asyncFlag = 0;
        if (SUCCEEDED(attrs->GetUINT32(MF_TRANSFORM_ASYNC, &asyncFlag)) && asyncFlag != 0) {
            async = true;
            hr = attrs->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            if (FAILED(hr)) {
                if (error) *error = hresultToString("MF_TRANSFORM_ASYNC_UNLOCK", hr);
                return false;
            }
        }
    }

    if (!configureTypes(cfg, error)) {
        return false;
    }

    m_mft->GetAttributes(&attrs);
    m_codecApi.Reset();
    m_mft.As(&m_codecApi);
    configureCodecApi(cfg);

    queryOutputInfo();
    refreshSequenceHeaderFromOutputType();

    hr = m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("BEGIN_STREAMING", hr);
        return false;
    }
    hr = m_mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("START_OF_STREAM", hr);
        return false;
    }

    if (async) {
        hr = m_mft.As(&m_eventGen);
        if (FAILED(hr) || !m_eventGen) {
            if (error) *error = hresultToString("QueryInterface IMFMediaEventGenerator", hr);
            return false;
        }
    }

    std::wstring lower = toLowerWide(friendly);
    if (lower.find(L"quick sync") != std::wstring::npos ||
        lower.find(L"intel") != std::wstring::npos) {
        m_encoderName = "Intel QSV H.264";
    } else if (lower.find(L"nvidia") != std::wstring::npos) {
        m_encoderName = "NVIDIA NVENC H.264";
    } else if (lower.find(L"amd") != std::wstring::npos ||
               lower.find(L"advanced micro devices") != std::wstring::npos) {
        m_encoderName = "AMD AMF H.264";
    } else if (hardware) {
        m_encoderName = "Hardware H.264 (" + wideToUtf8(friendly) + ")";
    } else {
        m_encoderName = "Software H.264";
    }
    m_isHardware = hardware;
    m_isAsync = async;
    return true;
}

bool MfEncoder::configureTypes(const Config& cfg, std::string* error) {
    const ULONG profilesToTry[] = {eAVEncH264VProfile_Base, eAVEncH264VProfile_Main};
    std::string lastError;

    auto makeInputType = [&](Microsoft::WRL::ComPtr<IMFMediaType>& type) -> HRESULT {
        HRESULT hr = MFCreateMediaType(&type);
        if (FAILED(hr)) return hr;
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(m_width),
                           static_cast<UINT32>(m_height));
        MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(m_fps), 1);
        MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        type->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(m_bitrateKbps) * 1000u);
        return S_OK;
    };

    auto makeOutputType = [&](Microsoft::WRL::ComPtr<IMFMediaType>& type, ULONG profile) -> HRESULT {
        HRESULT hr = MFCreateMediaType(&type);
        if (FAILED(hr)) return hr;
        type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        type->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(m_bitrateKbps) * 1000u);
        type->SetUINT32(MF_MT_MPEG2_PROFILE, profile);
        MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(m_width),
                           static_cast<UINT32>(m_height));
        MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(m_fps), 1);
        MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        return S_OK;
    };

    Microsoft::WRL::ComPtr<IMFMediaType> inType;
    if (FAILED(makeInputType(inType))) {
        if (error) *error = "failed to create NV12 input media type";
        return false;
    }

    for (ULONG profile : profilesToTry) {
        Microsoft::WRL::ComPtr<IMFMediaType> outType;
        if (FAILED(makeOutputType(outType, profile))) continue;

        // Output type first (most encoders require this order), then input.
        HRESULT hrOut = m_mft->SetOutputType(0, outType.Get(), 0);
        if (SUCCEEDED(hrOut)) {
            HRESULT hrIn = m_mft->SetInputType(0, inType.Get(), 0);
            if (SUCCEEDED(hrIn)) {
                return true;
            }
            lastError = hresultToString("SetInputType(NV12)", hrIn);
            m_mft->SetOutputType(0, nullptr, 0);
        } else {
            lastError = hresultToString("SetOutputType(H264)", hrOut);
        }

        // Some MFTs want input first; try that as well.
        HRESULT hrIn = m_mft->SetInputType(0, inType.Get(), 0);
        if (SUCCEEDED(hrIn)) {
            hrOut = m_mft->SetOutputType(0, outType.Get(), 0);
            if (SUCCEEDED(hrOut)) {
                return true;
            }
            lastError = hresultToString("SetOutputType(H264)", hrOut);
            m_mft->SetInputType(0, nullptr, 0);
        }
    }

    if (error) *error = lastError.empty() ? "failed to configure media types" : lastError;
    return false;
}

void MfEncoder::configureCodecApi(const Config& cfg) {
    ICodecAPI* api = m_codecApi.Get();
    if (!api) {
        MF_DEBUG("ICodecAPI not available on this MFT");
        return;
    }

    const ULONG bitrateBps = static_cast<ULONG>(std::max(100, cfg.bitrateKbps)) * 1000u;

    // Low latency, no B-frames for screen sharing responsiveness.
    (void)setCodecValue(api, CODECAPI_AVLowLatencyMode, makeVariantBool(TRUE));
    (void)setCodecValue(api, CODECAPI_AVEncMPVDefaultBPictureCount, makeVariantUI4(0));
    // Constrained Baseline (profile-level-id=42e01f) disables CABAC.
    (void)setCodecValue(api, CODECAPI_AVEncH264CABACEnable, makeVariantBool(FALSE));

    if (cfg.rateControl == Config::RateControl::Cbr) {
        const ULONG bufferSize = std::max<ULONG>(65536u, bitrateBps / 4u);
        // Strict CBR with a tight quarter-second VBV buffer: LowDelayVBR let Intel
        // QSV emit 100-223 KB IDR keyframes that triggered PLI storms on Wi-Fi.
        (void)setCodecValue(api, CODECAPI_AVEncCommonRateControlMode,
                            makeVariantUI4(eAVEncCommonRateControlMode_CBR));
        (void)setCodecValue(api, CODECAPI_AVEncCommonMeanBitRate, makeVariantUI4(bitrateBps));
        (void)setCodecValue(api, CODECAPI_AVEncCommonMaxBitRate, makeVariantUI4(bitrateBps));
        (void)setCodecValue(api, CODECAPI_AVEncCommonBufferSize, makeVariantUI4(bufferSize));
        MF_DEBUG("rate control: CBR bitrate=%lu buffer=%lu", bitrateBps, bufferSize);
    } else {
        const ULONG maxBitrateBps = static_cast<ULONG>(
            std::min<uint64_t>(static_cast<uint64_t>(bitrateBps) * 3ull / 2ull, 60000000ull));
        const ULONG bufferSize = std::max<ULONG>(131072u, bitrateBps / 2u);

        HRESULT hrMode = setCodecValue(api, CODECAPI_AVEncCommonRateControlMode,
                                       makeVariantUI4(eAVEncCommonRateControlMode_PeakConstrainedVBR));
        const char* modeName = "PeakConstrainedVBR";
        if (FAILED(hrMode)) {
            hrMode = setCodecValue(api, CODECAPI_AVEncCommonRateControlMode,
                                   makeVariantUI4(eAVEncCommonRateControlMode_LowDelayVBR));
            modeName = "LowDelayVBR";
        }
        if (FAILED(hrMode)) {
            hrMode = setCodecValue(api, CODECAPI_AVEncCommonRateControlMode,
                                   makeVariantUI4(eAVEncCommonRateControlMode_CBR));
            modeName = "CBR";
        }
        (void)setCodecValue(api, CODECAPI_AVEncCommonMeanBitRate, makeVariantUI4(bitrateBps));
        (void)setCodecValue(api, CODECAPI_AVEncCommonMaxBitRate, makeVariantUI4(maxBitrateBps));
        (void)setCodecValue(api, CODECAPI_AVEncCommonBufferSize, makeVariantUI4(bufferSize));
        (void)setCodecValue(api, CODECAPI_AVEncCommonQuality,
                            makeVariantUI4(static_cast<ULONG>(std::clamp(cfg.quality, 1, 100))));
        // 35u keeps maxQp crispness and 12 Mbps PeakConstrainedVBR while avoiding
        // QSV's 22ms+ high-complexity TU preset, keeping encode ~10-15ms for 50-60 fps.
        (void)setCodecValue(api, CODECAPI_AVEncCommonQualityVsSpeed, makeVariantUI4(35u));
        if (cfg.maxQp > 0) {
            (void)setCodecValue(api, CODECAPI_AVEncVideoMinQP, makeVariantUI4(12u));
            (void)setCodecValue(api, CODECAPI_AVEncVideoMaxQP,
                                makeVariantUI4(static_cast<ULONG>(std::clamp(cfg.maxQp, 12, 51))));
        }
        MF_DEBUG("rate control: %s(hr=0x%08lX) bitrate=%lu max=%lu buffer=%lu maxQp=%d quality=%d",
                 modeName, static_cast<unsigned long>(hrMode), bitrateBps, maxBitrateBps,
                 bufferSize, cfg.maxQp, cfg.quality);
    }

    // Long GOP: periodic IDR bursts destabilize remote desktop sessions, so
    // keyframes come from connect, monitor switch, and PLI/kf recovery instead.
    const ULONG gopSize =
        std::max<ULONG>(600u, static_cast<ULONG>(std::max(1, m_fps)) * 10u);
    (void)setCodecValue(api, CODECAPI_AVEncMPVGOPSize, makeVariantUI4(gopSize));
}

void MfEncoder::queryOutputInfo() {
    MFT_OUTPUT_STREAM_INFO osi{};
    memset(&osi, 0, sizeof(osi));
    if (SUCCEEDED(m_mft->GetOutputStreamInfo(0, &osi))) {
        m_mftProvidesSamples = (osi.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) != 0;
        size_t capacity = std::max<size_t>(osi.cbSize, 1024);
        capacity = std::max<size_t>(capacity, 1024 * 1024);
        if (capacity > m_outCapacity) {
            m_outCapacity = capacity;
        }
    } else {
        m_outCapacity = std::max<size_t>(m_outCapacity, 4 * 1024 * 1024);
    }
}

void MfEncoder::refreshSequenceHeaderFromOutputType() {
    Microsoft::WRL::ComPtr<IMFMediaType> curOut;
    if (FAILED(m_mft->GetOutputCurrentType(0, &curOut)) || !curOut) return;
    UINT32 blobSize = 0;
    if (FAILED(curOut->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobSize)) || blobSize == 0) {
        return;
    }
    std::vector<uint8_t> blob(blobSize);
    UINT32 written = blobSize;
    if (FAILED(curOut->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, blob.data(), blobSize, &written))) {
        return;
    }
    blob.resize(std::min<size_t>(blob.size(), written));
    for (auto& nal : parseNalUnits(blob.data(), blob.size())) {
        if (nal.type == 7 && !m_sps.empty()) continue;
        if (nal.type == 7) m_sps = nal.bytes;
        if (nal.type == 8) m_pps = nal.bytes;
    }
}

bool MfEncoder::ensureOutputSample(size_t minCapacity) {
    if (m_outSample && m_outBuffer && m_outCapacity >= minCapacity) {
        m_outBuffer->SetCurrentLength(0);
        return true;
    }
    m_outSample.Reset();
    m_outBuffer.Reset();
    size_t capacity = std::max(m_outCapacity, minCapacity);
    capacity = std::max<size_t>(capacity, 1024 * 1024);
    if (capacity > 64u * 1024u * 1024u) capacity = 64u * 1024u * 1024u; // sanity cap
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(capacity), &m_outBuffer);
    if (FAILED(hr)) return false;
    hr = MFCreateSample(&m_outSample);
    if (FAILED(hr)) {
        m_outBuffer.Reset();
        return false;
    }
    hr = m_outSample->AddBuffer(m_outBuffer.Get());
    if (FAILED(hr)) {
        m_outSample.Reset();
        m_outBuffer.Reset();
        return false;
    }
    m_outCapacity = capacity;
    return true;
}

bool MfEncoder::renegotiateOutputType() {
    Microsoft::WRL::ComPtr<IMFMediaType> newType;
    HRESULT hr = m_mft->GetOutputAvailableType(0, 0, &newType);
    if (FAILED(hr) || !newType) {
        MF_DEBUG("GetOutputAvailableType failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    hr = m_mft->SetOutputType(0, newType.Get(), 0);
    {
        UINT32 profile = 0;
        newType->GetUINT32(MF_MT_MPEG2_PROFILE, &profile);
        UINT32 seqSize = 0;
        newType->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &seqSize);
        MF_DEBUG("renegotiate output type -> SetOutputType hr=0x%08lX profile=0x%lX seq=%lu",
                 static_cast<unsigned long>(hr), static_cast<unsigned long>(profile), seqSize);
    }
    m_outSample.Reset();
    m_outBuffer.Reset();
    m_outCapacity = 0;
    queryOutputInfo();
    refreshSequenceHeaderFromOutputType();
    return SUCCEEDED(hr);
}

bool MfEncoder::drainOutput(EncodedFrame& out, bool& gotOutput, std::string* error) {
    for (int attempt = 0; attempt < 8; ++attempt) {
        Microsoft::WRL::ComPtr<IMFSample> provided;
        if (!m_mftProvidesSamples) {
            if (!ensureOutputSample(512 * 1024)) {
                if (error) *error = "failed to allocate output sample";
                return false;
            }
            provided = m_outSample;
        }

        MFT_OUTPUT_DATA_BUFFER db{};
        db.dwStreamID = 0;
        db.pSample = provided.Get();
        DWORD status = 0;
        HRESULT hr = m_mft->ProcessOutput(0, 1, &db, &status);

        MF_DEBUG("ProcessOutput attempt=%d provided=%s hr=0x%08lX status=0x%lX", attempt,
                 provided ? "caller" : "mft", static_cast<unsigned long>(hr),
                 static_cast<unsigned long>(status));
        if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
            return true;
        }
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            renegotiateOutputType();
            if (m_isAsync) {
                // Async MFT: the output event is consumed; wait for the next
                // METransformHaveOutput before calling ProcessOutput again.
                return true;
            }
            continue;
        }
        if (FAILED(hr)) {
            if (error) {
                MFT_OUTPUT_STREAM_INFO dbgOsi{};
                m_mft->GetOutputStreamInfo(0, &dbgOsi);
                char extra[192];
                std::snprintf(extra, sizeof(extra),
                              " [provided=%s flagProvides=%d cbSize=%lu flags=0x%lx status=0x%lx]",
                              provided ? "caller" : "mft", m_mftProvidesSamples ? 1 : 0,
                              static_cast<unsigned long>(dbgOsi.cbSize),
                              static_cast<unsigned long>(dbgOsi.dwFlags),
                              static_cast<unsigned long>(status));
                *error = hresultToString("ProcessOutput", hr) + extra;
            }
            return false;
        }

        Microsoft::WRL::ComPtr<IMFSample> resultSample;
        if (db.pSample) {
            if (db.pSample == provided.Get()) {
                resultSample = provided;
            } else {
                resultSample.Attach(db.pSample);
            }
        }
        if (db.pEvents) {
            db.pEvents->Release();
            db.pEvents = nullptr;
        }

        if (resultSample) {
            Microsoft::WRL::ComPtr<IMFMediaBuffer> contiguous;
            IMFMediaBuffer* rawBuffer = nullptr;
            hr = resultSample->ConvertToContiguousBuffer(&rawBuffer);
            if (SUCCEEDED(hr) && rawBuffer) {
                contiguous.Attach(rawBuffer);
                BYTE* ptr = nullptr;
                DWORD maxLen = 0;
                DWORD curLen = 0;
                hr = contiguous->Lock(&ptr, &maxLen, &curLen);
                if (SUCCEEDED(hr)) {
                    const size_t bytes = curLen > 0 ? static_cast<size_t>(curLen)
                                                    : static_cast<size_t>(maxLen);
                    if (bytes > 0) {
                        UINT32 cleanPoint = 0;
                        const bool isSyncPoint =
                            SUCCEEDED(resultSample->GetUINT32(MFSampleExtension_CleanPoint,
                                                              &cleanPoint)) &&
                            cleanPoint != 0;
                        buildOutputFrame(ptr, bytes, isSyncPoint, false, out);
                        gotOutput = true;
                    }
                    contiguous->Unlock();
                }
            }
        }

        if (gotOutput) {
            return true;
        }
        // Continue draining (rarely an encoder may emit multiple outputs).
    }
    return true;
}

bool MfEncoder::pollEvent(EncodedFrame& out, bool& gotOutput, std::string* error) {
    if (!m_eventGen) return true;
    Microsoft::WRL::ComPtr<IMFMediaEvent> event;
    HRESULT hr = m_eventGen->GetEvent(MF_EVENT_FLAG_NO_WAIT, &event);
    if (!event) {
        if (hr == MF_E_SHUTDOWN) {
            if (error) *error = "MFT event generator shut down";
            return false;
        }
        return true; // MF_E_NO_EVENTS_AVAILABLE
    }
    MediaEventType type = MEUnknown;
    event->GetType(&type);
    MF_DEBUG("event type=%lu", static_cast<unsigned long>(type));
    HRESULT status = S_OK;
    event->GetStatus(&status);
    if (FAILED(status)) {
        if (error) *error = hresultToString("MFT event status", status);
        return false;
    }

    if (type == METransformNeedInput) {
        m_needInputPending = true;
    } else if (type == METransformHaveOutput) {
        if (!drainOutput(out, gotOutput, error)) {
            return false;
        }
    }
    return true;
}

bool MfEncoder::waitForNeedInput(int timeoutMs, std::string* error) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (!m_needInputPending) {
        EncodedFrame dummy;
        bool got = false;
        if (!pollEvent(dummy, got, error)) return false;
        if (m_needInputPending) break;
        if (std::chrono::steady_clock::now() >= deadline) {
            if (error) *error = "timed out waiting for METransformNeedInput";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

bool MfEncoder::waitForOutput(int timeoutMs, EncodedFrame& out, std::string* error) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    bool gotOutput = false;
    while (!gotOutput) {
        if (!pollEvent(out, gotOutput, error)) return false;
        if (gotOutput) return true;
        if (std::chrono::steady_clock::now() >= deadline) {
            if (error) *error = "timed out waiting for METransformHaveOutput";
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void MfEncoder::buildOutputFrame(const uint8_t* data, size_t size, bool syncPointFlag,
                                 bool forceKeyframe, EncodedFrame& out) {
    std::vector<NalUnit> nals = parseNalUnits(data, size);

    bool hasIdr = false;
    bool hasSps = false;
    bool hasPps = false;
    for (const auto& nal : nals) {
        if (nal.type == 7) {
            m_sps = nal.bytes;
            hasSps = true;
        } else if (nal.type == 8) {
            m_pps = nal.bytes;
            hasPps = true;
        } else if (nal.type == 5) {
            hasIdr = true;
        }
    }
    (void)hasSps;
    (void)hasPps;

    const bool key = hasIdr || syncPointFlag || forceKeyframe;
    MF_DEBUG("output frame#%llu bytes=%zu nals=%zu hasIdr=%d sync=%d force=%d key=%d",
             static_cast<unsigned long long>(m_frameIndex), size, nals.size(), hasIdr ? 1 : 0,
             syncPointFlag ? 1 : 0, forceKeyframe ? 1 : 0, key ? 1 : 0);

    out.data.clear();
    out.keyframe = false;

    if (key) {
        // WebRTC expects a clean Annex-B access unit: SPS + PPS followed by
        // VCL slices only. AUD/SEI/Filler NALs are stripped to avoid strict
        // hardware decoder stalls and malformed access-unit boundaries.
        if (!m_sps.empty()) out.data.insert(out.data.end(), m_sps.begin(), m_sps.end());
        if (!m_pps.empty()) out.data.insert(out.data.end(), m_pps.begin(), m_pps.end());
        for (const auto& nal : nals) {
            if (nal.type == 5 || nal.type == 1) {
                out.data.insert(out.data.end(), nal.bytes.begin(), nal.bytes.end());
            }
        }
    } else {
        for (const auto& nal : nals) {
            if (nal.type == 1) {
                out.data.insert(out.data.end(), nal.bytes.begin(), nal.bytes.end());
            }
        }
    }

    out.width = m_width;
    out.height = m_height;
    if (out.data.empty()) {
        MF_DEBUG("output frame#%llu dropped: no VCL NALs",
                 static_cast<unsigned long long>(m_frameIndex));
        return;
    }
    out.keyframe = key;
}

bool MfEncoder::encode(const uint8_t* bgra, int width, int height, int stride, bool forceKeyframe,
                       EncodedFrame& out, std::string* error) {
    out.data.clear();
    out.keyframe = false;

    if (!m_mft || !bgra) {
        if (error) *error = "encoder not initialized";
        return false;
    }
    if (width < m_width || height < m_height || stride < width * 4) {
        if (error) *error = "input frame smaller than encoder dimensions";
        return false;
    }

    bool force = forceKeyframe || m_keyframeRequested.exchange(false, std::memory_order_relaxed);
    if (m_firstFrame) {
        force = true;
        m_firstFrame = false;
    }
    if (force) {
        m_forceKeyframePending = true;
    }

    // Build NV12 input sample directly in an MF memory buffer.
    const size_t ySize = static_cast<size_t>(m_width) * static_cast<size_t>(m_height);
    const size_t nv12Size = ySize + (ySize / 2);

    Microsoft::WRL::ComPtr<IMFMediaBuffer> inBuffer;
    HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(nv12Size), &inBuffer);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("MFCreateMemoryBuffer", hr);
        return false;
    }
    BYTE* dst = nullptr;
    hr = inBuffer->Lock(&dst, nullptr, nullptr);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("IMFMediaBuffer::Lock", hr);
        return false;
    }
    const auto convertStart = std::chrono::steady_clock::now();
    bgraToNv12(bgra, stride, m_width, m_height, dst, dst + ySize);
    inBuffer->Unlock();
    inBuffer->SetCurrentLength(static_cast<DWORD>(nv12Size));
    m_lastConvertMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - convertStart)
            .count();

    Microsoft::WRL::ComPtr<IMFSample> inSample;
    hr = MFCreateSample(&inSample);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("MFCreateSample", hr);
        return false;
    }
    inSample->AddBuffer(inBuffer.Get());
    const LONGLONG frameDuration = 10000000LL / std::max(1, m_fps);
    const LONGLONG sampleTime = static_cast<LONGLONG>(m_frameIndex) * frameDuration;
    inSample->SetSampleTime(sampleTime);
    inSample->SetSampleDuration(frameDuration);
    ++m_frameIndex;

    if (m_forceKeyframePending && m_codecApi) {
        // Hardware MFTs (e.g. Intel QSV) expect VT_UI4 here, not VT_BOOL.
        VARIANT v = makeVariantUI4(1);
        HRESULT hrKey = m_codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &v);
        VariantClear(&v);
        MF_DEBUG("ForceKeyFrame SetValue hr=0x%08lX", static_cast<unsigned long>(hrKey));
        m_forceKeyframePending = false;
    }

    if (m_isAsync) {
        if (!m_needInputPending) {
            if (!waitForNeedInput(250, error)) {
                return false;
            }
        }
        const auto encodeStart = std::chrono::steady_clock::now();
        hr = m_mft->ProcessInput(0, inSample.Get(), 0);
        MF_DEBUG("ProcessInput hr=0x%08lX", static_cast<unsigned long>(hr));
        if (FAILED(hr)) {
            if (error) *error = hresultToString("ProcessInput", hr);
            return false;
        }
        m_needInputPending = false;

        const bool got = waitForOutput(250, out, error);
        m_lastEncodeMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                      encodeStart)
                .count();
        if (m_codecApi) {
            VARIANT off = makeVariantUI4(0);
            m_codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &off);
            VariantClear(&off);
        }
        if (got) {
            // Re-apply keyframe/SPS-PPS guarantee if the output was an IDR.
            out.width = m_width;
            out.height = m_height;
        }
        return got;
    }

    // Synchronous MFT path.
    const auto encodeStart = std::chrono::steady_clock::now();
    hr = m_mft->ProcessInput(0, inSample.Get(), 0);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("ProcessInput", hr);
        return false;
    }
    bool gotOutput = false;
    const bool drained = drainOutput(out, gotOutput, error);
    m_lastEncodeMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - encodeStart)
            .count();
    if (m_codecApi) {
        VARIANT off = makeVariantUI4(0);
        m_codecApi->SetValue(&CODECAPI_AVEncVideoForceKeyFrame, &off);
        VariantClear(&off);
    }
    if (!drained) {
        return false;
    }
    if (gotOutput) {
        out.width = m_width;
        out.height = m_height;
    }
    // No output yet (e.g. software MFT buffering frames) is not an error.
    return true;
}
