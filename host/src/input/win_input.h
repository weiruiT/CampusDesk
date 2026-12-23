#pragma once

#include <windows.h>

#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

class WinInput {
public:
    WinInput() = default;
    ~WinInput() = default;

    void setMonitorRect(const RECT& rect);

    void moveAbsolute(double x, double y);
    void moveRelative(int dx, int dy);
    void mouseButton(int button, bool down, std::optional<double> x = std::nullopt,
                     std::optional<double> y = std::nullopt);
    void mouseWheel(int dx, int dy);

    // Maps W3C KeyboardEvent.code to Win32 VK + scan code.
    static bool lookupKey(const std::string& domCode, uint16_t& vk, uint16_t& scan,
                          bool& extended);

    // Sends a key down/up event. vkHint is an optional Win32 VK fallback.
    bool keyEvent(const std::string& domCode, int vkHint, bool down);

    // Injects UTF-8 text as KEYEVENTF_UNICODE key events.
    void injectUnicodeText(const std::string& utf8);

    // Releases all currently held keys and mouse buttons.
    void releaseAll();

    // Clipboard sync (UTF-8). pollClipboardChange returns true and fills outUtf8 when
    // the clipboard text changed due to another application.
    bool setClipboardText(const std::string& utf8);
    bool pollClipboardChange(std::string& outUtf8);

    // Decodes PNG/image bytes via Windows Imaging Component (WIC) and writes both
    // CF_DIB and registered "PNG" formats to the Windows clipboard.
    bool setClipboardImagePng(const uint8_t* data, size_t size, int* outWidth = nullptr,
                              int* outHeight = nullptr, std::string* error = nullptr);

    // Offline self-test: decodes a tiny embedded 2x2 PNG via WIC into a CF_DIB buffer
    // without touching the real Windows clipboard.
    static bool runClipboardImageSelfTest(std::string* error = nullptr);

private:
    struct HeldKey {
        uint16_t vk = 0;
        uint16_t scan = 0;
        bool extended = false;
    };

    void moveAbsoluteLocked(double x, double y);

    std::mutex m_inputMutex;
    RECT m_monitor{0, 0, 0, 0};
    std::vector<HeldKey> m_heldKeys;
    unsigned int m_heldButtons = 0;

    std::mutex m_clipMutex;
    uint32_t m_clipLastSeq = 0;
    uint32_t m_clipIgnoreSeq = 0;
    std::string m_clipLastText;
};
