#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <vector>

enum class CaptureResult { Frame, Timeout, AccessLost, Error };

struct FrameView {
    const uint8_t* data = nullptr; // BGRA8, top-down, 4 bytes per pixel
    int width = 0;
    int height = 0;
    int stride = 0; // bytes per row
    int64_t qpc = 0;
};

struct MonitorInfo {
    uint32_t adapterIndex = 0; // index within IDXGIFactory1::EnumAdapters1
    uint32_t outputIndex = 0;  // index within IDXGIAdapter1::EnumOutputs
    std::wstring adapterName;
    std::wstring deviceName;
    RECT rect{};
    int width = 0;
    int height = 0;
};

class DxgiCapture {
public:
    DxgiCapture();
    ~DxgiCapture();
    DxgiCapture(const DxgiCapture&) = delete;
    DxgiCapture& operator=(const DxgiCapture&) = delete;

    // Enumerates all DXGI adapters and outputs that are attached to the desktop.
    static std::vector<MonitorInfo> enumerateMonitors();
    static const char* rotationName(DXGI_MODE_ROTATION rotation);

    // Initializes Desktop Duplication on the selected attached monitor.
    bool init(int monitorIndex, std::string* error = nullptr);
    void shutdown();

    // Acquires the next desktop frame.
    // Returns Timeout when the desktop is idle (no encoding work required).
    // Returns AccessLost after releasing and re-initializing duplication.
    CaptureResult acquireFrame(int timeoutMs, FrameView& out, std::string* error = nullptr);

    int width() const { return m_width; }
    int height() const { return m_height; }
    RECT monitorRect() const { return m_rect; }
    int monitorIndex() const { return m_monitorIndex; }
    int lastMonitorIndex() const { return m_monitorIndex; }
    bool isInitialized() const { return m_duplication != nullptr; }
    uint64_t frameCount() const { return m_frameCount; }
    bool pointerVisible() const { return m_pointerVisible; }
    DXGI_MODE_ROTATION rotation() const { return m_rotation; }
    int sourceWidth() const { return m_sourceWidth; }
    int sourceHeight() const { return m_sourceHeight; }
    double lastCaptureMs() const { return m_lastCaptureMs; }

private:
    bool createDeviceAndDuplication(std::string* error);
    bool createStagingTexture(std::string* error);
    bool ensureStagingTexture(int width, int height, DXGI_FORMAT format, std::string* error);
    void updateOutputMetrics(IDXGIOutput* output, const DXGI_OUTDUPL_DESC* duplDesc);
    void releaseDuplication();
    void releaseAll();
    void updateOutputInfo();
    void compositeCursor(std::vector<uint8_t>& buffer, int width, int height);
    bool captureInitialSnapshot();
    bool captureSnapshotViaGdi();

    Microsoft::WRL::ComPtr<ID3D11Device> m_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> m_context;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> m_duplication;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_staging;
    std::vector<uint8_t> m_frame;

    int m_monitorIndex = 0;
    uint32_t m_adapterIndex = 0;
    uint32_t m_outputIndex = 0;
    RECT m_rect{};
    int m_width = 0;
    int m_height = 0;
    DXGI_MODE_ROTATION m_rotation = DXGI_MODE_ROTATION_IDENTITY;
    DXGI_FORMAT m_stagingFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
    int m_sourceWidth = 0;
    int m_sourceHeight = 0;
    uint64_t m_frameCount = 0;
    bool m_hasInitialFrame = false;
    bool m_initialCursorApplied = false;
    bool m_capturingInitial = false;
    double m_lastCaptureMs = 0.0;

    std::vector<uint8_t> m_pointerShape;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO m_pointerInfo{};
    bool m_hasPointerShape = false;
    POINT m_pointerPos{0, 0};
    bool m_pointerVisible = false;
    bool m_pointerPosValid = false;
};
