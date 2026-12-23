#include "capture/dxgi_capture.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace {

std::string hresultToString(const char* what, HRESULT hr) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%s failed (hr=0x%08lX)", what, static_cast<unsigned long>(hr));
    return buf;
}

} // namespace

DxgiCapture::DxgiCapture() = default;

DxgiCapture::~DxgiCapture() { shutdown(); }

const char* DxgiCapture::rotationName(DXGI_MODE_ROTATION rotation) {
    switch (rotation) {
        case DXGI_MODE_ROTATION_IDENTITY:
            return "IDENTITY";
        case DXGI_MODE_ROTATION_ROTATE90:
            return "ROTATE90";
        case DXGI_MODE_ROTATION_ROTATE180:
            return "ROTATE180";
        case DXGI_MODE_ROTATION_ROTATE270:
            return "ROTATE270";
        case DXGI_MODE_ROTATION_UNSPECIFIED:
            return "UNSPECIFIED";
        default:
            return "UNKNOWN";
    }
}

std::vector<MonitorInfo> DxgiCapture::enumerateMonitors() {
    std::vector<MonitorInfo> result;

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        return result;
    }

    for (uint32_t adapterIndex = 0;; ++adapterIndex) {
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapters1(adapterIndex, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (FAILED(hr)) {
            break;
        }

        DXGI_ADAPTER_DESC1 adapterDesc{};
        adapter->GetDesc1(&adapterDesc);

        for (uint32_t outputIndex = 0;; ++outputIndex) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(outputIndex, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (FAILED(hr)) {
                break;
            }

            DXGI_OUTPUT_DESC desc{};
            if (FAILED(output->GetDesc(&desc))) {
                continue;
            }
            if (!desc.AttachedToDesktop) {
                continue; // skip inactive virtual displays (e.g. OrayIddDriver Device)
            }

            MonitorInfo info;
            info.adapterIndex = adapterIndex;
            info.outputIndex = outputIndex;
            info.adapterName = adapterDesc.Description;
            info.deviceName = desc.DeviceName;
            info.rect = desc.DesktopCoordinates;
            info.width = info.rect.right - info.rect.left;
            info.height = info.rect.bottom - info.rect.top;
            if (info.width <= 0 || info.height <= 0) {
                continue;
            }
            result.push_back(std::move(info));
        }
    }
    return result;
}

bool DxgiCapture::init(int monitorIndex, std::string* error) {
    releaseAll();

    m_monitorIndex = monitorIndex;
    auto monitors = enumerateMonitors();
    if (monitors.empty()) {
        if (error) *error = "no active desktop outputs found";
        return false;
    }
    if (monitorIndex < 0 || monitorIndex >= static_cast<int>(monitors.size())) {
        if (error) {
            *error = "monitor index " + std::to_string(monitorIndex) + " out of range (available: " +
                     std::to_string(monitors.size()) + ")";
        }
        return false;
    }

    const MonitorInfo& mon = monitors[static_cast<size_t>(monitorIndex)];
    m_adapterIndex = mon.adapterIndex;
    m_outputIndex = mon.outputIndex;
    m_rect = mon.rect;
    m_width = mon.width;
    m_height = mon.height;

    return createDeviceAndDuplication(error);
}

bool DxgiCapture::createDeviceAndDuplication(std::string* error) {
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        if (error) *error = hresultToString("CreateDXGIFactory1", hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
    hr = factory->EnumAdapters1(m_adapterIndex, &adapter);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("EnumAdapters1", hr);
        return false;
    }

    D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                  D3D_FEATURE_LEVEL_10_0};
    D3D_FEATURE_LEVEL obtained = D3D_FEATURE_LEVEL_11_0;
    hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels,
                           static_cast<UINT>(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION,
                           &m_device, &obtained, &m_context);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("D3D11CreateDevice", hr);
        return false;
    }

    return createStagingTexture(error);
}

bool DxgiCapture::createStagingTexture(std::string* error) {
    releaseDuplication();

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    HRESULT hr = m_device.As(&dxgiDevice);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("QueryInterface IDXGIDevice", hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(&adapter);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("IDXGIDevice::GetAdapter", hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    hr = adapter->EnumOutputs(m_outputIndex, &output);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("EnumOutputs", hr);
        return false;
    }

    DXGI_OUTPUT_DESC desc{};
    if (SUCCEEDED(output->GetDesc(&desc))) {
        RECT r = desc.DesktopCoordinates;
        int w = r.right - r.left;
        int h = r.bottom - r.top;
        if (w > 0 && h > 0) {
            m_rect = r;
            m_width = w;
            m_height = h;
        }
    }

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
    hr = output.As(&output1);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("QueryInterface IDXGIOutput1", hr);
        return false;
    }

    hr = output1->DuplicateOutput(m_device.Get(), &m_duplication);
    if (FAILED(hr)) {
        if (error) {
            *error = hresultToString("DuplicateOutput", hr);
            if (hr == DXGI_ERROR_ACCESS_DENIED) {
                *error += " (output is already being duplicated or on a secure desktop)";
            } else if (hr == DXGI_ERROR_UNSUPPORTED) {
                *error += " (desktop duplication unsupported on this output)";
            } else if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
                *error += " (duplication unavailable, e.g. remote session or secure desktop)";
            }
        }
        return false;
    }

    DXGI_OUTDUPL_DESC duplDesc{};
    m_duplication->GetDesc(&duplDesc);
    m_rotation = duplDesc.Rotation;
    updateOutputMetrics(output.Get(), &duplDesc);

    int rawW = 0;
    int rawH = 0;
    if (duplDesc.ModeDesc.Width && duplDesc.ModeDesc.Height) {
        rawW = static_cast<int>(duplDesc.ModeDesc.Width);
        rawH = static_cast<int>(duplDesc.ModeDesc.Height);
    } else {
        rawW = m_width;
        rawH = m_height;
    }
    if ((m_rotation == DXGI_MODE_ROTATION_ROTATE90 ||
         m_rotation == DXGI_MODE_ROTATION_ROTATE270) &&
        rawW == m_width && rawH == m_height && rawW != rawH) {
        // Rotated outputs are duplicated from an unrotated texture.
        std::swap(rawW, rawH);
    }

    if (!ensureStagingTexture(rawW, rawH, DXGI_FORMAT_B8G8R8A8_UNORM, error)) {
        releaseDuplication();
        return false;
    }

    m_frame.assign(static_cast<size_t>(m_width) * static_cast<size_t>(m_height) * 4, 0);
    m_pointerShape.clear();
    m_hasPointerShape = false;
    m_pointerPosValid = false;
    m_pointerVisible = false;
    captureInitialSnapshot();
    return true;
}

void DxgiCapture::updateOutputMetrics(IDXGIOutput* output, const DXGI_OUTDUPL_DESC* duplDesc) {
    if (output) {
        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc))) {
            RECT r = desc.DesktopCoordinates;
            const int w = r.right - r.left;
            const int h = r.bottom - r.top;
            if (w > 0 && h > 0) {
                m_rect = r;
                m_width = w;
                m_height = h;
            }
        }
    }
    if (!duplDesc) return;
    (void)duplDesc;
}

bool DxgiCapture::ensureStagingTexture(int width, int height, DXGI_FORMAT format,
                                       std::string* error) {
    if (width <= 0 || height <= 0) {
        if (error) *error = "invalid staging texture dimensions";
        return false;
    }
    if (m_staging) {
        D3D11_TEXTURE2D_DESC current{};
        m_staging->GetDesc(&current);
        if (current.Width == static_cast<UINT>(width) &&
            current.Height == static_cast<UINT>(height) && current.Format == format) {
            m_sourceWidth = width;
            m_sourceHeight = height;
            return true;
        }
        m_staging.Reset();
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(width);
    td.Height = static_cast<UINT>(height);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.SampleDesc.Quality = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;

    HRESULT hr = m_device->CreateTexture2D(&td, nullptr, &m_staging);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("CreateTexture2D(staging)", hr);
        return false;
    }
    m_sourceWidth = width;
    m_sourceHeight = height;
    m_stagingFormat = format;
    return true;
}

void DxgiCapture::releaseDuplication() {
    m_duplication.Reset();
    m_staging.Reset();
    m_pointerShape.clear();
    m_hasPointerShape = false;
    m_pointerPosValid = false;
    m_pointerVisible = false;
    m_hasInitialFrame = false;
    m_initialCursorApplied = false;
}

void DxgiCapture::releaseAll() {
    releaseDuplication();
    m_frame.clear();
    m_context.Reset();
    m_device.Reset();
}

void DxgiCapture::shutdown() { releaseAll(); }

bool DxgiCapture::captureSnapshotViaGdi() {
    if (m_width <= 0 || m_height <= 0) {
        return false;
    }
    const size_t rowBytes = static_cast<size_t>(m_width) * 4;
    const size_t total = rowBytes * static_cast<size_t>(m_height);
    if (total == 0) {
        return false;
    }

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) {
        return false;
    }
    HDC memDc = CreateCompatibleDC(screenDc);
    if (!memDc) {
        ReleaseDC(nullptr, screenDc);
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = m_width;
    bmi.bmiHeader.biHeight = -m_height; // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (dib && bits) {
        HGDIOBJ old = SelectObject(memDc, dib);
        if (old && old != HGDI_ERROR) {
            if (BitBlt(memDc, 0, 0, m_width, m_height, screenDc, m_rect.left, m_rect.top,
                       SRCCOPY | CAPTUREBLT)) {
                GdiFlush();
                if (m_frame.size() != total) {
                    m_frame.resize(total);
                }
                std::memcpy(m_frame.data(), bits, total);
                ok = true;
            }
            SelectObject(memDc, old);
        }
    }
    if (dib) {
        DeleteObject(dib);
    }
    DeleteDC(memDc);
    ReleaseDC(nullptr, screenDc);
    return ok;
}

bool DxgiCapture::captureInitialSnapshot() {
    m_hasInitialFrame = false;
    m_initialCursorApplied = false;
    if (m_capturingInitial || !m_duplication || m_width <= 0 || m_height <= 0) {
        return false;
    }
    m_capturingInitial = true;

    FrameView view;
    std::string err;
    const CaptureResult res = acquireFrame(30, view, &err);
    bool ok = false;
    if (res == CaptureResult::Frame && view.data == m_frame.data() &&
        view.width == m_width && view.height == m_height) {
        ok = true;
        m_initialCursorApplied = true;
    } else if (captureSnapshotViaGdi()) {
        ok = true;
    }

    m_capturingInitial = false;
    m_hasInitialFrame = ok;
    return ok;
}

CaptureResult DxgiCapture::acquireFrame(int timeoutMs, FrameView& out, std::string* error) {
    if (!m_duplication) {
        // Try to (re)initialize on demand (e.g. after a previous access loss).
        std::string err;
        if (!m_device) {
            if (!init(m_monitorIndex, &err)) {
                if (error) *error = err;
                return CaptureResult::Error;
            }
        } else if (!createStagingTexture(&err)) {
            if (error) *error = err;
            return CaptureResult::Error;
        }
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    Microsoft::WRL::ComPtr<IDXGIResource> desktopResource;
    HRESULT hr = m_duplication->AcquireNextFrame(static_cast<UINT>(std::max(0, timeoutMs)),
                                                 &frameInfo, &desktopResource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        if (m_hasInitialFrame && !m_frame.empty()) {
            m_hasInitialFrame = false;
            const auto start = std::chrono::steady_clock::now();
            if (!m_initialCursorApplied) {
                compositeCursor(m_frame, m_width, m_height);
            }
            m_initialCursorApplied = false;
            LARGE_INTEGER qpc{};
            QueryPerformanceCounter(&qpc);
            out.data = m_frame.data();
            out.width = m_width;
            out.height = m_height;
            out.stride = m_width * 4;
            out.qpc = qpc.QuadPart;
            m_lastCaptureMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
                    .count();
            ++m_frameCount;
            return CaptureResult::Frame;
        }
        return CaptureResult::Timeout;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        // Release and re-initialize duplication cleanly for the next call.
        std::string err;
        if (!createStagingTexture(&err)) {
            // Device may have been removed; fall back to a full re-init next call.
            releaseAll();
        }
        if (error) *error = "access lost, reinitializing duplication";
        return CaptureResult::AccessLost;
    }
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            releaseAll();
        }
        if (error) *error = hresultToString("AcquireNextFrame", hr);
        return CaptureResult::Error;
    }

    auto releaseFrameGuard = [this]() { m_duplication->ReleaseFrame(); };
    m_hasInitialFrame = false;
    m_initialCursorApplied = false;

    // Cursor shape update (must be queried while we own the frame).
    if (frameInfo.PointerShapeBufferSize > 0) {
        m_pointerShape.resize(frameInfo.PointerShapeBufferSize);
        UINT required = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO shapeInfo{};
        HRESULT shapeHr = m_duplication->GetFramePointerShape(
            static_cast<UINT>(m_pointerShape.size()), m_pointerShape.data(), &required, &shapeInfo);
        if (shapeHr == DXGI_ERROR_MORE_DATA && required > 0) {
            m_pointerShape.resize(required);
            shapeHr = m_duplication->GetFramePointerShape(
                static_cast<UINT>(m_pointerShape.size()), m_pointerShape.data(), &required,
                &shapeInfo);
        }
        if (SUCCEEDED(shapeHr)) {
            if (required > 0 && required < m_pointerShape.size()) {
                m_pointerShape.resize(required);
            }
            m_pointerInfo = shapeInfo;
            m_hasPointerShape = true;
        } else if (shapeHr == DXGI_ERROR_ACCESS_LOST) {
            releaseFrameGuard();
            releaseAll();
            if (error) *error = "access lost during GetFramePointerShape";
            return CaptureResult::AccessLost;
        }
    }

    if (frameInfo.LastMouseUpdateTime.QuadPart != 0 || !m_pointerPosValid) {
        m_pointerPos = frameInfo.PointerPosition.Position;
        m_pointerVisible = frameInfo.PointerPosition.Visible != FALSE;
        m_pointerPosValid = true;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> desktopTexture;
    hr = desktopResource.As(&desktopTexture);
    if (FAILED(hr)) {
        releaseFrameGuard();
        if (error) *error = hresultToString("QueryInterface ID3D11Texture2D", hr);
        return CaptureResult::Error;
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    desktopTexture->GetDesc(&texDesc);
    if (!m_staging || texDesc.Width != static_cast<UINT>(m_sourceWidth) ||
        texDesc.Height != static_cast<UINT>(m_sourceHeight) ||
        texDesc.Format != m_stagingFormat) {
        std::string stErr;
        if (!ensureStagingTexture(static_cast<int>(texDesc.Width),
                                  static_cast<int>(texDesc.Height), texDesc.Format, &stErr)) {
            releaseFrameGuard();
            if (error) *error = stErr;
            return CaptureResult::Error;
        }
        m_stagingFormat = texDesc.Format;
    } else {
        m_sourceWidth = static_cast<int>(texDesc.Width);
        m_sourceHeight = static_cast<int>(texDesc.Height);
    }

    m_context->CopyResource(m_staging.Get(), desktopTexture.Get());
    releaseFrameGuard();

    const auto captureStart = std::chrono::steady_clock::now();
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = m_context->Map(m_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        if (error) *error = hresultToString("Map(staging)", hr);
        return CaptureResult::Error;
    }

    const int srcW = m_sourceWidth;
    const int srcH = m_sourceHeight;
    if ((m_rotation == DXGI_MODE_ROTATION_ROTATE90 ||
         m_rotation == DXGI_MODE_ROTATION_ROTATE270) &&
        srcW != srcH && m_width == srcW && m_height == srcH) {
        // Some drivers report DesktopCoordinates in unrotated space.
        std::swap(m_width, m_height);
    }
    const int outW = m_width;
    const int outH = m_height;
    const size_t rowBytes = static_cast<size_t>(outW) * 4;
    const size_t needed = rowBytes * static_cast<size_t>(outH);
    if (m_frame.size() != needed) {
        m_frame.resize(needed);
    }

    const uint8_t* src = static_cast<const uint8_t*>(mapped.pData);
    const size_t srcPitch = mapped.RowPitch;
    const DXGI_MODE_ROTATION rot = m_rotation;
    uint32_t* dst = reinterpret_cast<uint32_t*>(m_frame.data());

    if ((rot == DXGI_MODE_ROTATION_ROTATE90 || rot == DXGI_MODE_ROTATION_ROTATE270) &&
        outW == srcH && outH == srcW) {
        constexpr int kTile = 32;
        if (rot == DXGI_MODE_ROTATION_ROTATE90) {
            // dstX = srcH - 1 - srcY; dstY = srcX
            for (int sy0 = 0; sy0 < srcH; sy0 += kTile) {
                const int syEnd = std::min(sy0 + kTile, srcH);
                for (int sx0 = 0; sx0 < srcW; sx0 += kTile) {
                    const int sxEnd = std::min(sx0 + kTile, srcW);
                    for (int sy = sy0; sy < syEnd; ++sy) {
                        const uint8_t* srcRow =
                            src + static_cast<size_t>(sy) * srcPitch + static_cast<size_t>(sx0) * 4;
                        const int dstX = srcH - 1 - sy;
                        for (int sx = sx0; sx < sxEnd; ++sx) {
                            const uint32_t px = *reinterpret_cast<const uint32_t*>(
                                srcRow + static_cast<size_t>(sx - sx0) * 4);
                            dst[static_cast<size_t>(sx) * outW + dstX] = px;
                        }
                    }
                }
            }
        } else {
            // ROTATE270: dstX = srcY; dstY = srcW - 1 - srcX
            for (int sy0 = 0; sy0 < srcH; sy0 += kTile) {
                const int syEnd = std::min(sy0 + kTile, srcH);
                for (int sx0 = 0; sx0 < srcW; sx0 += kTile) {
                    const int sxEnd = std::min(sx0 + kTile, srcW);
                    for (int sy = sy0; sy < syEnd; ++sy) {
                        const uint8_t* srcRow =
                            src + static_cast<size_t>(sy) * srcPitch + static_cast<size_t>(sx0) * 4;
                        const size_t dstX = static_cast<size_t>(sy);
                        for (int sx = sx0; sx < sxEnd; ++sx) {
                            const uint32_t px = *reinterpret_cast<const uint32_t*>(
                                srcRow + static_cast<size_t>(sx - sx0) * 4);
                            dst[static_cast<size_t>(srcW - 1 - sx) * outW + dstX] = px;
                        }
                    }
                }
            }
        }
    } else if (rot == DXGI_MODE_ROTATION_ROTATE180 && outW == srcW && outH == srcH) {
        for (int sy = 0; sy < srcH; ++sy) {
            const uint8_t* srcRow = src + static_cast<size_t>(sy) * srcPitch;
            uint32_t* dstRow = dst + static_cast<size_t>(srcH - 1 - sy) * outW;
            for (int sx = 0; sx < srcW; ++sx) {
                const uint32_t px =
                    *reinterpret_cast<const uint32_t*>(srcRow + static_cast<size_t>(sx) * 4);
                dstRow[srcW - 1 - sx] = px;
            }
        }
    } else if (outW == srcW && outH == srcH) {
        if (srcPitch == rowBytes) {
            std::memcpy(dst, src, needed);
        } else {
            for (int y = 0; y < outH; ++y) {
                std::memcpy(m_frame.data() + static_cast<size_t>(y) * rowBytes,
                            src + static_cast<size_t>(y) * srcPitch, rowBytes);
            }
        }
    } else {
        // Fallback if rotation metadata and texture dimensions disagree.
        const int copyW = std::min(outW, srcW);
        const int copyH = std::min(outH, srcH);
        const size_t copyBytes = static_cast<size_t>(copyW) * 4;
        for (int y = 0; y < copyH; ++y) {
            std::memcpy(m_frame.data() + static_cast<size_t>(y) * rowBytes,
                        src + static_cast<size_t>(y) * srcPitch, copyBytes);
        }
    }
    m_context->Unmap(m_staging.Get(), 0);
    m_lastCaptureMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - captureStart)
            .count();

    // Composite the hardware cursor in logical upright coordinates after rotation.
    compositeCursor(m_frame, outW, outH);

    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);

    out.data = m_frame.data();
    out.width = outW;
    out.height = outH;
    out.stride = static_cast<int>(rowBytes);
    out.qpc = qpc.QuadPart;
    ++m_frameCount;
    return CaptureResult::Frame;
}

void DxgiCapture::updateOutputInfo() {
    // Reserved for future use; output info is refreshed in createStagingTexture().
}

void DxgiCapture::compositeCursor(std::vector<uint8_t>& buffer, int width, int height) {
    if (!m_pointerVisible || !m_hasPointerShape || m_pointerShape.empty()) {
        return;
    }
    const DXGI_OUTDUPL_POINTER_SHAPE_INFO& si = m_pointerInfo;
    if (si.Width == 0 || si.Height == 0 || si.Pitch == 0) {
        return;
    }

    int shapeW = static_cast<int>(si.Width);
    int shapeH = static_cast<int>(si.Height);
    const bool mono = (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME);
    if (mono) {
        // For monochrome pointers, Height covers both the AND and XOR masks.
        shapeH /= 2;
    }
    if (shapeW <= 0 || shapeH <= 0) {
        return;
    }

    // DXGI gives the pointer position relative to the output, and specifies that
    // the shape's top-left corner is drawn at that position (hot spot is already
    // accounted for by the OS).
    const int left = m_pointerPos.x;
    const int top = m_pointerPos.y;

    const int startCol = std::max(0, -left);
    const int endCol = std::min(shapeW, width - left);
    const int startRow = std::max(0, -top);
    const int endRow = std::min(shapeH, height - top);
    if (startCol >= endCol || startRow >= endRow) {
        return;
    }

    const size_t pitch = si.Pitch;
    const uint8_t* shape = m_pointerShape.data();
    const size_t shapeSize = m_pointerShape.size();

    auto readShape = [&](size_t offset, uint8_t& value) -> bool {
        if (offset >= shapeSize) return false;
        value = shape[offset];
        return true;
    };

    if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
        for (int row = startRow; row < endRow; ++row) {
            const size_t shapeRow = static_cast<size_t>(row) * pitch;
            uint8_t* dstRow = buffer.data() +
                              (static_cast<size_t>(top + row) * static_cast<size_t>(width) +
                               static_cast<size_t>(left)) *
                                  4;
            for (int col = startCol; col < endCol; ++col) {
                const size_t off = shapeRow + static_cast<size_t>(col) * 4;
                if (off + 4 > shapeSize) break;
                const uint8_t sb = shape[off + 0];
                const uint8_t sg = shape[off + 1];
                const uint8_t sr = shape[off + 2];
                const uint8_t sa = shape[off + 3];
                if (sa == 0) continue;
                uint8_t* dst = dstRow + static_cast<size_t>(col) * 4;
                if (sa == 255) {
                    dst[0] = sb;
                    dst[1] = sg;
                    dst[2] = sr;
                    dst[3] = 255;
                } else {
                    const unsigned inv = 255u - sa;
                    dst[0] = static_cast<uint8_t>((sb * sa + dst[0] * inv) / 255u);
                    dst[1] = static_cast<uint8_t>((sg * sa + dst[1] * inv) / 255u);
                    dst[2] = static_cast<uint8_t>((sr * sa + dst[2] * inv) / 255u);
                    dst[3] = 255;
                }
            }
        }
    } else if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        const size_t xorBase = static_cast<size_t>(shapeH) * pitch;
        for (int row = startRow; row < endRow; ++row) {
            uint8_t* dstRow = buffer.data() +
                              (static_cast<size_t>(top + row) * static_cast<size_t>(width) +
                               static_cast<size_t>(left)) *
                                  4;
            for (int col = startCol; col < endCol; ++col) {
                const size_t byteOff = static_cast<size_t>(col >> 3);
                const uint8_t bit = static_cast<uint8_t>(0x80u >> (col & 7));
                uint8_t andByte = 0;
                uint8_t xorByte = 0;
                if (!readShape(static_cast<size_t>(row) * pitch + byteOff, andByte)) continue;
                if (!readShape(xorBase + static_cast<size_t>(row) * pitch + byteOff, xorByte)) {
                    continue;
                }
                const uint32_t andMask = (andByte & bit) ? 0xFFFFFFFFu : 0xFF000000u;
                const uint32_t xorMask = (xorByte & bit) ? 0x00FFFFFFu : 0x00000000u;
                uint32_t* dst = reinterpret_cast<uint32_t*>(dstRow + static_cast<size_t>(col) * 4);
                uint32_t px = 0;
                std::memcpy(&px, dst, sizeof(px));
                px = (px & andMask) ^ xorMask;
                px |= 0xFF000000u;
                std::memcpy(dst, &px, sizeof(px));
            }
        }
    } else if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
        for (int row = startRow; row < endRow; ++row) {
            const size_t shapeRow = static_cast<size_t>(row) * pitch;
            uint8_t* dstRow = buffer.data() +
                              (static_cast<size_t>(top + row) * static_cast<size_t>(width) +
                               static_cast<size_t>(left)) *
                                  4;
            for (int col = startCol; col < endCol; ++col) {
                const size_t off = shapeRow + static_cast<size_t>(col) * 4;
                if (off + 4 > shapeSize) break;
                uint32_t srcPx = 0;
                std::memcpy(&srcPx, shape + off, sizeof(srcPx));
                uint32_t* dst = reinterpret_cast<uint32_t*>(dstRow + static_cast<size_t>(col) * 4);
                uint32_t dstPx = 0;
                std::memcpy(&dstPx, dst, sizeof(dstPx));
                if (srcPx & 0xFF000000u) {
                    dstPx = (dstPx ^ srcPx) | 0xFF000000u;
                } else {
                    dstPx = srcPx | 0xFF000000u;
                }
                std::memcpy(dst, &dstPx, sizeof(dstPx));
            }
        }
    }
}
