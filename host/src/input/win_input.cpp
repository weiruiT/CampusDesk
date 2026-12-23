#include "input/win_input.h"

#include <objbase.h>
#include <initguid.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

namespace {

struct KeyDef {
    const char* code;
    uint16_t vk;
    uint16_t scan;
    bool extended;
};

// W3C UI Events KeyboardEvent.code -> Win32 VK + set-1 hardware scan code.
const KeyDef kKeyTable[] = {
    // Letters
    {"KeyA", 'A', 0x1E, false}, {"KeyB", 'B', 0x30, false}, {"KeyC", 'C', 0x2E, false},
    {"KeyD", 'D', 0x20, false}, {"KeyE", 'E', 0x12, false}, {"KeyF", 'F', 0x21, false},
    {"KeyG", 'G', 0x22, false}, {"KeyH", 'H', 0x23, false}, {"KeyI", 'I', 0x17, false},
    {"KeyJ", 'J', 0x24, false}, {"KeyK", 'K', 0x25, false}, {"KeyL", 'L', 0x26, false},
    {"KeyM", 'M', 0x32, false}, {"KeyN", 'N', 0x31, false}, {"KeyO", 'O', 0x18, false},
    {"KeyP", 'P', 0x19, false}, {"KeyQ", 'Q', 0x10, false}, {"KeyR", 'R', 0x13, false},
    {"KeyS", 'S', 0x1F, false}, {"KeyT", 'T', 0x14, false}, {"KeyU", 'U', 0x16, false},
    {"KeyV", 'V', 0x2F, false}, {"KeyW", 'W', 0x11, false}, {"KeyX", 'X', 0x2D, false},
    {"KeyY", 'Y', 0x15, false}, {"KeyZ", 'Z', 0x2C, false},

    // Digits
    {"Digit0", '0', 0x0B, false}, {"Digit1", '1', 0x02, false}, {"Digit2", '2', 0x03, false},
    {"Digit3", '3', 0x04, false}, {"Digit4", '4', 0x05, false}, {"Digit5", '5', 0x06, false},
    {"Digit6", '6', 0x07, false}, {"Digit7", '7', 0x08, false}, {"Digit8", '8', 0x09, false},
    {"Digit9", '9', 0x0A, false},

    // Function keys
    {"F1", VK_F1, 0x3B, false},   {"F2", VK_F2, 0x3C, false},   {"F3", VK_F3, 0x3D, false},
    {"F4", VK_F4, 0x3E, false},   {"F5", VK_F5, 0x3F, false},   {"F6", VK_F6, 0x40, false},
    {"F7", VK_F7, 0x41, false},   {"F8", VK_F8, 0x42, false},   {"F9", VK_F9, 0x43, false},
    {"F10", VK_F10, 0x44, false}, {"F11", VK_F11, 0x57, false}, {"F12", VK_F12, 0x58, false},
    {"F13", VK_F13, 0x64, false}, {"F14", VK_F14, 0x65, false}, {"F15", VK_F15, 0x66, false},
    {"F16", VK_F16, 0x67, false}, {"F17", VK_F17, 0x68, false}, {"F18", VK_F18, 0x69, false},
    {"F19", VK_F19, 0x6A, false}, {"F20", VK_F20, 0x6B, false}, {"F21", VK_F21, 0x6C, false},
    {"F22", VK_F22, 0x6D, false}, {"F23", VK_F23, 0x6E, false}, {"F24", VK_F24, 0x76, false},

    // Modifiers
    {"ShiftLeft", VK_LSHIFT, 0x2A, false},
    {"ShiftRight", VK_RSHIFT, 0x36, false},
    {"ControlLeft", VK_LCONTROL, 0x1D, false},
    {"ControlRight", VK_RCONTROL, 0x1D, true},
    {"AltLeft", VK_LMENU, 0x38, false},
    {"AltRight", VK_RMENU, 0x38, true},
    {"MetaLeft", VK_LWIN, 0x5B, true},
    {"MetaRight", VK_RWIN, 0x5C, true},
    {"OSLeft", VK_LWIN, 0x5B, true},
    {"OSRight", VK_RWIN, 0x5C, true},
    {"CapsLock", VK_CAPITAL, 0x3A, false},
    {"NumLock", VK_NUMLOCK, 0x45, true},
    {"ScrollLock", VK_SCROLL, 0x46, false},

    // Navigation / editing
    {"ArrowLeft", VK_LEFT, 0x4B, true},
    {"ArrowUp", VK_UP, 0x48, true},
    {"ArrowRight", VK_RIGHT, 0x4D, true},
    {"ArrowDown", VK_DOWN, 0x50, true},
    {"Home", VK_HOME, 0x47, true},
    {"End", VK_END, 0x4F, true},
    {"PageUp", VK_PRIOR, 0x49, true},
    {"PageDown", VK_NEXT, 0x51, true},
    {"Insert", VK_INSERT, 0x52, true},
    {"Delete", VK_DELETE, 0x53, true},
    {"Enter", VK_RETURN, 0x1C, false},
    {"Escape", VK_ESCAPE, 0x01, false},
    {"Esc", VK_ESCAPE, 0x01, false},
    {"Tab", VK_TAB, 0x0F, false},
    {"Backspace", VK_BACK, 0x0E, false},
    {"Space", VK_SPACE, 0x39, false},
    {"ContextMenu", VK_APPS, 0x5D, true},
    {"PrintScreen", VK_SNAPSHOT, 0x37, true},
    {"Pause", VK_PAUSE, 0x45, false},

    // Punctuation / OEM keys
    {"Backquote", VK_OEM_3, 0x29, false},
    {"Minus", VK_OEM_MINUS, 0x0C, false},
    {"Equal", VK_OEM_PLUS, 0x0D, false},
    {"BracketLeft", VK_OEM_4, 0x1A, false},
    {"BracketRight", VK_OEM_6, 0x1B, false},
    {"Backslash", VK_OEM_5, 0x2B, false},
    {"Semicolon", VK_OEM_1, 0x27, false},
    {"Quote", VK_OEM_7, 0x28, false},
    {"Comma", VK_OEM_COMMA, 0x33, false},
    {"Period", VK_OEM_PERIOD, 0x34, false},
    {"Slash", VK_OEM_2, 0x35, false},
    {"IntlBackslash", VK_OEM_102, 0x56, false},
    {"IntlRo", VK_OEM_102, 0x73, false},
    {"IntlYen", VK_OEM_5, 0x7D, false},

    // Numpad
    {"Numpad0", VK_NUMPAD0, 0x52, false},      {"Numpad1", VK_NUMPAD1, 0x4F, false},
    {"Numpad2", VK_NUMPAD2, 0x50, false},      {"Numpad3", VK_NUMPAD3, 0x51, false},
    {"Numpad4", VK_NUMPAD4, 0x4B, false},      {"Numpad5", VK_NUMPAD5, 0x4C, false},
    {"Numpad6", VK_NUMPAD6, 0x4D, false},      {"Numpad7", VK_NUMPAD7, 0x47, false},
    {"Numpad8", VK_NUMPAD8, 0x48, false},      {"Numpad9", VK_NUMPAD9, 0x49, false},
    {"NumpadMultiply", VK_MULTIPLY, 0x37, false},
    {"NumpadAdd", VK_ADD, 0x4E, false},
    {"NumpadSubtract", VK_SUBTRACT, 0x4A, false},
    {"NumpadDecimal", VK_DECIMAL, 0x53, false},
    {"NumpadDivide", VK_DIVIDE, 0x35, true},
    {"NumpadEnter", VK_RETURN, 0x1C, true},
};

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                     nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(),
                        needed);
    return out;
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

bool openClipboardRetry() {
    for (int i = 0; i < 12; ++i) {
        if (OpenClipboard(nullptr)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

bool isExtendedVk(uint16_t vk) {
    switch (vk) {
        case VK_LEFT:
        case VK_UP:
        case VK_RIGHT:
        case VK_DOWN:
        case VK_HOME:
        case VK_END:
        case VK_PRIOR:
        case VK_NEXT:
        case VK_INSERT:
        case VK_DELETE:
        case VK_RCONTROL:
        case VK_RMENU:
        case VK_LWIN:
        case VK_RWIN:
        case VK_APPS:
        case VK_NUMLOCK:
        case VK_DIVIDE:
            return true;
        default:
            return false;
    }
}

struct CoInitScope {
    bool owned = false;

    CoInitScope() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owned = SUCCEEDED(hr);
    }
    ~CoInitScope() {
        if (owned) CoUninitialize();
    }
    CoInitScope(const CoInitScope&) = delete;
    CoInitScope& operator=(const CoInitScope&) = delete;
};

bool decodeImageToDib(const uint8_t* data, size_t size, std::vector<uint8_t>& outDib, int& outW,
                      int& outH, std::string* error) {
    auto fail = [&](const std::string& msg) {
        if (error) *error = msg;
        return false;
    };

    outDib.clear();
    outW = 0;
    outH = 0;

    if (data == nullptr || size == 0) {
        return fail("empty image data");
    }
    if (size > 32u * 1024u * 1024u) {
        return fail("image data too large");
    }

    CoInitScope co;

    using Microsoft::WRL::ComPtr;

    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(factory.GetAddressOf()));
    if (FAILED(hr) || !factory) {
        return fail("CoCreateInstance WICImagingFactory failed");
    }

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr) || !stream) {
        return fail("CreateStream failed");
    }
    hr = stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size));
    if (FAILED(hr)) {
        return fail("InitializeFromMemory failed");
    }

    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad,
                                          &decoder);
    if (FAILED(hr) || !decoder) {
        return fail("CreateDecoderFromStream failed");
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr) || !frame) {
        return fail("GetFrame failed");
    }

    UINT w = 0;
    UINT h = 0;
    hr = frame->GetSize(&w, &h);
    if (FAILED(hr)) {
        return fail("GetSize failed");
    }
    if (w == 0 || h == 0 || w > 16384 || h > 16384) {
        return fail("unsupported image dimensions");
    }

    ComPtr<IWICFormatConverter> converter;
    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr) || !converter) {
        return fail("CreateFormatConverter failed");
    }
    hr = converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone,
                               nullptr, 0.0, WICBitmapPaletteTypeMedianCut);
    if (FAILED(hr)) {
        return fail("FormatConverter Initialize failed");
    }

    const size_t stride = static_cast<size_t>(w) * 4u;
    const size_t pixelBytes = stride * static_cast<size_t>(h);
    std::vector<uint8_t> topDown(pixelBytes);
    hr = converter->CopyPixels(nullptr, static_cast<UINT>(stride), static_cast<UINT>(pixelBytes),
                               topDown.data());
    if (FAILED(hr)) {
        return fail("CopyPixels failed");
    }

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(w);
    bih.biHeight = static_cast<LONG>(h); // positive => bottom-up DIB
    bih.biPlanes = 1;
    bih.biBitCount = 32;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = static_cast<DWORD>(pixelBytes);

    outDib.resize(sizeof(BITMAPINFOHEADER) + pixelBytes);
    std::memcpy(outDib.data(), &bih, sizeof(BITMAPINFOHEADER));
    uint8_t* dst = outDib.data() + sizeof(BITMAPINFOHEADER);
    for (int y = static_cast<int>(h) - 1; y >= 0; --y) {
        const uint8_t* src = topDown.data() + static_cast<size_t>(y) * stride;
        std::memcpy(dst, src, stride);
        dst += stride;
    }

    outW = static_cast<int>(w);
    outH = static_cast<int>(h);
    return true;
}

} // namespace

void WinInput::setMonitorRect(const RECT& rect) {
    std::lock_guard<std::mutex> lock(m_inputMutex);
    m_monitor = rect;
}

bool WinInput::lookupKey(const std::string& domCode, uint16_t& vk, uint16_t& scan,
                         bool& extended) {
    for (const auto& def : kKeyTable) {
        if (domCode == def.code) {
            vk = def.vk;
            scan = def.scan;
            extended = def.extended;
            return true;
        }
    }
    return false;
}

void WinInput::moveAbsoluteLocked(double x, double y) {
    const double cx = x < 0.0 ? 0.0 : (x > 1.0 ? 1.0 : x);
    const double cy = y < 0.0 ? 0.0 : (y > 1.0 ? 1.0 : y);

    RECT mon = m_monitor;
    if (mon.right <= mon.left || mon.bottom <= mon.top) {
        mon.left = 0;
        mon.top = 0;
        mon.right = GetSystemMetrics(SM_CXSCREEN);
        mon.bottom = GetSystemMetrics(SM_CYSCREEN);
    }

    const int monW = mon.right - mon.left;
    const int monH = mon.bottom - mon.top;

    int px = mon.left + static_cast<int>(cx * static_cast<double>(monW));
    int py = mon.top + static_cast<int>(cy * static_cast<double>(monH));
    if (px >= mon.right) px = mon.right - 1;
    if (py >= mon.bottom) py = mon.bottom - 1;
    if (px < mon.left) px = mon.left;
    if (py < mon.top) py = mon.top;

    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    const int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    const int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (vw <= 1 || vh <= 1) return;

    long nx = static_cast<long>(
        std::llround(static_cast<double>(px - vx) * 65535.0 / static_cast<double>(vw - 1)));
    long ny = static_cast<long>(
        std::llround(static_cast<double>(py - vy) * 65535.0 / static_cast<double>(vh - 1)));
    nx = std::clamp<long>(nx, 0, 65535);
    ny = std::clamp<long>(ny, 0, 65535);

    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = nx;
    input.mi.dy = ny;
    input.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
    SendInput(1, &input, sizeof(INPUT));
}

void WinInput::moveAbsolute(double x, double y) {
    std::lock_guard<std::mutex> lock(m_inputMutex);
    moveAbsoluteLocked(x, y);
}

void WinInput::moveRelative(int dx, int dy) {
    std::lock_guard<std::mutex> lock(m_inputMutex);
    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dx = dx;
    input.mi.dy = dy;
    input.mi.dwFlags = MOUSEEVENTF_MOVE;
    SendInput(1, &input, sizeof(INPUT));
}

void WinInput::mouseButton(int button, bool down, std::optional<double> x,
                           std::optional<double> y) {
    std::lock_guard<std::mutex> lock(m_inputMutex);

    if (x.has_value() && y.has_value()) {
        moveAbsoluteLocked(*x, *y);
    }

    DWORD flag = 0;
    unsigned int bit = 0;
    switch (button) {
        case 0:
            flag = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
            bit = 1u << 0;
            break;
        case 1:
            flag = down ? MOUSEEVENTF_MIDDLEDOWN : MOUSEEVENTF_MIDDLEUP;
            bit = 1u << 1;
            break;
        case 2:
            flag = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
            bit = 1u << 2;
            break;
        default:
            return;
    }

    INPUT input{};
    input.type = INPUT_MOUSE;
    input.mi.dwFlags = flag;
    SendInput(1, &input, sizeof(INPUT));

    if (down) {
        m_heldButtons |= bit;
    } else {
        m_heldButtons &= ~bit;
    }
}

void WinInput::mouseWheel(int dx, int dy) {
    std::lock_guard<std::mutex> lock(m_inputMutex);
    if (dy != 0) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(dy));
        input.mi.dwFlags = MOUSEEVENTF_WHEEL;
        SendInput(1, &input, sizeof(INPUT));
    }
    if (dx != 0) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.mouseData = static_cast<DWORD>(static_cast<LONG>(dx));
        input.mi.dwFlags = MOUSEEVENTF_HWHEEL;
        SendInput(1, &input, sizeof(INPUT));
    }
}

bool WinInput::keyEvent(const std::string& domCode, int vkHint, bool down) {
    uint16_t vk = 0;
    uint16_t scan = 0;
    bool extended = false;

    if (!lookupKey(domCode, vk, scan, extended)) {
        if (vkHint > 0 && vkHint <= 0xFF) {
            vk = static_cast<uint16_t>(vkHint);
            UINT mapped = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
            scan = static_cast<uint16_t>(mapped & 0xFF);
            extended = isExtendedVk(vk);
        } else {
            return false;
        }
    }

    std::lock_guard<std::mutex> lock(m_inputMutex);

    INPUT input{};
    input.type = INPUT_KEYBOARD;
    input.ki.wVk = vk;
    input.ki.wScan = scan;
    input.ki.dwFlags = (down ? 0u : KEYEVENTF_KEYUP) | (extended ? KEYEVENTF_EXTENDEDKEY : 0u);
    SendInput(1, &input, sizeof(INPUT));

    if (down) {
        bool alreadyHeld = false;
        for (const auto& k : m_heldKeys) {
            if (k.vk == vk && k.scan == scan && k.extended == extended) {
                alreadyHeld = true;
                break;
            }
        }
        if (!alreadyHeld) {
            m_heldKeys.push_back({vk, scan, extended});
        }
    } else {
        for (auto it = m_heldKeys.begin(); it != m_heldKeys.end(); ++it) {
            if (it->vk == vk && it->scan == scan && it->extended == extended) {
                m_heldKeys.erase(it);
                break;
            }
        }
    }
    return true;
}

void WinInput::injectUnicodeText(const std::string& utf8) {
    std::wstring text = utf8ToWide(utf8);
    if (text.empty()) return;

    std::lock_guard<std::mutex> lock(m_inputMutex);

    std::vector<INPUT> batch;
    batch.reserve(256);
    auto flush = [&]() {
        if (!batch.empty()) {
            SendInput(static_cast<UINT>(batch.size()), batch.data(), sizeof(INPUT));
            batch.clear();
        }
    };

    for (wchar_t wc : text) {
        INPUT down{};
        down.type = INPUT_KEYBOARD;
        down.ki.wVk = 0;
        down.ki.wScan = static_cast<WORD>(wc);
        down.ki.dwFlags = KEYEVENTF_UNICODE;
        batch.push_back(down);

        INPUT up{};
        up.type = INPUT_KEYBOARD;
        up.ki.wVk = 0;
        up.ki.wScan = static_cast<WORD>(wc);
        up.ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
        batch.push_back(up);

        if (batch.size() >= 200) {
            flush();
        }
    }
    flush();
}

void WinInput::releaseAll() {
    std::lock_guard<std::mutex> lock(m_inputMutex);

    for (auto it = m_heldKeys.rbegin(); it != m_heldKeys.rend(); ++it) {
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = it->vk;
        input.ki.wScan = it->scan;
        input.ki.dwFlags = KEYEVENTF_KEYUP | (it->extended ? KEYEVENTF_EXTENDEDKEY : 0u);
        SendInput(1, &input, sizeof(INPUT));
    }
    m_heldKeys.clear();

    if (m_heldButtons & (1u << 0)) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = MOUSEEVENTF_LEFTUP;
        SendInput(1, &input, sizeof(INPUT));
    }
    if (m_heldButtons & (1u << 1)) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = MOUSEEVENTF_MIDDLEUP;
        SendInput(1, &input, sizeof(INPUT));
    }
    if (m_heldButtons & (1u << 2)) {
        INPUT input{};
        input.type = INPUT_MOUSE;
        input.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
        SendInput(1, &input, sizeof(INPUT));
    }
    m_heldButtons = 0;
}

bool WinInput::setClipboardText(const std::string& utf8) {
    std::wstring wide = utf8ToWide(utf8);
    if (wide.empty() && !utf8.empty()) {
        return false;
    }

    if (!openClipboardRetry()) {
        return false;
    }

    bool ok = false;
    if (EmptyClipboard()) {
        const size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
        HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (mem) {
            void* ptr = GlobalLock(mem);
            if (ptr) {
                std::memcpy(ptr, wide.c_str(), bytes);
                GlobalUnlock(mem);
                if (SetClipboardData(CF_UNICODETEXT, mem)) {
                    ok = true;
                    mem = nullptr; // ownership transferred to clipboard
                }
            }
            if (mem) {
                GlobalFree(mem);
            }
        }
    }
    CloseClipboard();

    if (ok) {
        std::lock_guard<std::mutex> lock(m_clipMutex);
        uint32_t seq = GetClipboardSequenceNumber();
        m_clipLastSeq = seq;
        m_clipIgnoreSeq = seq;
        m_clipLastText = utf8;
    }
    return ok;
}

bool WinInput::pollClipboardChange(std::string& outUtf8) {
    const uint32_t seq = GetClipboardSequenceNumber();
    if (seq == 0) return false;

    {
        std::lock_guard<std::mutex> lock(m_clipMutex);
        if (seq == m_clipLastSeq) return false;
        m_clipLastSeq = seq;
        if (seq == m_clipIgnoreSeq) return false;
    }

    if (!IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        return false;
    }
    if (!openClipboardRetry()) {
        return false;
    }

    std::string text;
    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (handle) {
        const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(handle));
        if (ptr) {
            text = wideToUtf8(std::wstring(ptr));
            GlobalUnlock(handle);
        }
    }
    CloseClipboard();

    if (text.empty()) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_clipMutex);
        if (text == m_clipLastText) return false;
        m_clipLastText = text;
    }
    outUtf8 = std::move(text);
    return true;
}

bool WinInput::setClipboardImagePng(const uint8_t* data, size_t size, int* outWidth,
                                    int* outHeight, std::string* error) {
    std::vector<uint8_t> dib;
    int w = 0;
    int h = 0;
    if (!decodeImageToDib(data, size, dib, w, h, error)) {
        return false;
    }

    bool ok = false;
    {
        std::lock_guard<std::mutex> lock(m_clipMutex);
        if (!openClipboardRetry()) {
            if (error) *error = "OpenClipboard failed";
            return false;
        }

        if (EmptyClipboard()) {
            bool dibOk = false;
            HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, dib.size());
            if (hDib) {
                void* ptr = GlobalLock(hDib);
                if (ptr) {
                    std::memcpy(ptr, dib.data(), dib.size());
                    GlobalUnlock(hDib);
                    if (SetClipboardData(CF_DIB, hDib)) {
                        dibOk = true;
                        hDib = nullptr; // ownership transferred to clipboard
                    }
                }
                if (hDib) {
                    GlobalFree(hDib);
                }
            }

            bool pngOk = true;
            static const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
            if (pngFmt != 0) {
                pngOk = false;
                HGLOBAL hPng = GlobalAlloc(GMEM_MOVEABLE, size);
                if (hPng) {
                    void* ptr = GlobalLock(hPng);
                    if (ptr) {
                        std::memcpy(ptr, data, size);
                        GlobalUnlock(hPng);
                        if (SetClipboardData(pngFmt, hPng)) {
                            pngOk = true;
                            hPng = nullptr; // ownership transferred to clipboard
                        }
                    }
                    if (hPng) {
                        GlobalFree(hPng);
                    }
                }
            }

            ok = dibOk && pngOk;
        }
        CloseClipboard();

        if (ok) {
            const DWORD seq = GetClipboardSequenceNumber();
            m_clipIgnoreSeq = seq;
            m_clipLastSeq = seq;
            m_clipLastText.clear();
        }
    }

    if (!ok) {
        if (error && error->empty()) *error = "clipboard write failed";
        return false;
    }
    if (outWidth) *outWidth = w;
    if (outHeight) *outHeight = h;
    return true;
}

bool WinInput::runClipboardImageSelfTest(std::string* error) {
    // Minimal valid 2x2 RGBA PNG (red top row, green bottom row).
    static const uint8_t kPng[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
        0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x02,
        0x08, 0x06, 0x00, 0x00, 0x00, 0x72, 0xB6, 0x0D, 0x24, 0x00, 0x00, 0x00,
        0x10, 0x49, 0x44, 0x41, 0x54, 0x78, 0xDA, 0x63, 0xF8, 0xCF, 0xC0, 0xF0,
        0x1F, 0x0C, 0x41, 0x04, 0x00, 0x28, 0xE5, 0x05, 0xFB, 0xE2, 0x2D, 0x46,
        0x50, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60,
        0x82,
    };

    std::vector<uint8_t> dib;
    int w = 0;
    int h = 0;
    std::string err;
    if (!decodeImageToDib(kPng, sizeof(kPng), dib, w, h, &err)) {
        if (error) *error = err.empty() ? "WIC decode failed" : err;
        return false;
    }

    const size_t expected = sizeof(BITMAPINFOHEADER) + 2u * 2u * 4u;
    if (w != 2 || h != 2 || dib.size() != expected) {
        if (error) *error = "unexpected decoded image dimensions";
        return false;
    }

    BITMAPINFOHEADER bih{};
    std::memcpy(&bih, dib.data(), sizeof(BITMAPINFOHEADER));
    if (bih.biSize != sizeof(BITMAPINFOHEADER) || bih.biWidth != 2 || bih.biHeight != 2 ||
        bih.biPlanes != 1 || bih.biBitCount != 32 || bih.biCompression != BI_RGB ||
        bih.biSizeImage != 16u) {
        if (error) *error = "unexpected CF_DIB header";
        return false;
    }
    return true;
}
