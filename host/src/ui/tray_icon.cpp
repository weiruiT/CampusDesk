#include "ui/tray_icon.h"

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <future>
#include <utility>
#include <vector>

namespace {

constexpr wchar_t kWindowClassName[] = L"CampusDeskTrayWindowClass";
constexpr wchar_t kWindowTitle[] = L"CampusDesk Tray";

constexpr UINT kMsgTrayCallback = WM_APP + 1;
constexpr UINT kMsgStatusUpdate = WM_APP + 2;
constexpr UINT kMsgNotification = WM_APP + 3;

constexpr UINT kTrayIconId = 1;

constexpr UINT kMenuOpenDir = 1001;
constexpr UINT kMenuDisconnect = 1002;
constexpr UINT kMenuExit = 1003;

constexpr int kIconSize = 32;
constexpr int kSubSamples = 4;

std::wstring utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int size = static_cast<int>(utf8.size());
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), size, nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), size, out.data(), needed);
    return out;
}

template <size_t N>
void copyWideTrunc(wchar_t (&dst)[N], const std::wstring& src) {
    size_t count = src.size();
    if (count > N - 1) count = N - 1;
    // Do not split a UTF-16 surrogate pair at the truncation boundary.
    if (count > 0 && count < src.size() && src[count - 1] >= 0xD800 &&
        src[count - 1] <= 0xDBFF) {
        --count;
    }
    if (count > 0) std::copy_n(src.data(), count, dst);
    dst[count] = L'\0';
}

struct Rgba {
    double r = 0.0;
    double g = 0.0;
    double b = 0.0;
    double a = 0.0;
};

struct RoundRect {
    double x0;
    double y0;
    double x1;
    double y1;
    double radius;
};

double roundRectDistance(double x, double y, const RoundRect& rc) {
    const double cx = (rc.x0 + rc.x1) * 0.5;
    const double cy = (rc.y0 + rc.y1) * 0.5;
    const double hx = (rc.x1 - rc.x0) * 0.5;
    const double hy = (rc.y1 - rc.y0) * 0.5;
    const double radius = std::min({rc.radius, hx, hy});
    const double dx = std::abs(x - cx) - (hx - radius);
    const double dy = std::abs(y - cy) - (hy - radius);
    const double ox = dx > 0.0 ? dx : 0.0;
    const double oy = dy > 0.0 ? dy : 0.0;
    const double outside = std::sqrt(ox * ox + oy * oy);
    const double inside = std::min(std::max(dx, dy), 0.0);
    return outside + inside - radius;
}

void blendOver(Rgba& dst, double r, double g, double b, double srcAlpha) {
    if (srcAlpha <= 0.0) return;
    if (srcAlpha > 1.0) srcAlpha = 1.0;
    const double inv = 1.0 - srcAlpha;
    dst.r = r * srcAlpha + dst.r * inv;
    dst.g = g * srcAlpha + dst.g * inv;
    dst.b = b * srcAlpha + dst.b * inv;
    dst.a = srcAlpha + dst.a * inv;
}

uint8_t toByte(double v) {
    const long rounded = std::lround(v * 255.0);
    return static_cast<uint8_t>(std::clamp(rounded, 0L, 255L));
}

// Renders a 32x32 alpha-blended monitor badge: warm-paper border, charcoal body,
// and a blue (idle) or glowing terracotta (active) screen accent.
HICON createMonitorIcon(bool active) {
    constexpr RoundRect kPaperBadge{1.0, 1.0, 31.0, 31.0, 7.0};
    constexpr RoundRect kCharcoalBadge{3.0, 3.0, 29.0, 29.0, 5.0};
    constexpr RoundRect kScreen{8.0, 7.0, 24.0, 17.5, 2.5};
    constexpr RoundRect kScreenHighlight{11.0, 10.5, 21.0, 12.5, 1.0};
    constexpr RoundRect kStand{14.0, 17.5, 18.0, 21.0, 0.8};
    constexpr RoundRect kBase{10.0, 21.0, 22.0, 23.5, 1.2};

    const double paperR = 0xFA / 255.0;
    const double paperG = 0xF9 / 255.0;
    const double paperB = 0xF7 / 255.0;

    const double charcoalR = 0x18 / 255.0;
    const double charcoalG = 0x20 / 255.0;
    const double charcoalB = 0x2A / 255.0;

    const double accentR = (active ? 0xD9 : 0x3B) / 255.0;
    const double accentG = (active ? 0x77 : 0x72) / 255.0;
    const double accentB = (active ? 0x57 : 0xA6) / 255.0;

    const double brightR = (active ? 0xF2 : 0x6E) / 255.0;
    const double brightG = (active ? 0x9E : 0xA0) / 255.0;
    const double brightB = (active ? 0x80 : 0xCC) / 255.0;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kIconSize;
    bmi.bmiHeader.biHeight = -kIconSize;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDc = GetDC(nullptr);
    if (!screenDc) return nullptr;

    void* bits = nullptr;
    HBITMAP colorBitmap = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screenDc);
    if (!colorBitmap || !bits) {
        if (colorBitmap) DeleteObject(colorBitmap);
        return nullptr;
    }

    BYTE maskBits[kIconSize * (kIconSize / 8)] = {};
    auto* pixels = static_cast<uint8_t*>(bits);

    for (int py = 0; py < kIconSize; ++py) {
        for (int px = 0; px < kIconSize; ++px) {
            Rgba accum{};
            for (int sy = 0; sy < kSubSamples; ++sy) {
                for (int sx = 0; sx < kSubSamples; ++sx) {
                    const double x = px + (sx + 0.5) / kSubSamples;
                    const double y = py + (sy + 0.5) / kSubSamples;

                    Rgba sample{};
                    if (roundRectDistance(x, y, kPaperBadge) <= 0.0) {
                        blendOver(sample, paperR, paperG, paperB, 1.0);
                    }
                    if (roundRectDistance(x, y, kCharcoalBadge) <= 0.0) {
                        blendOver(sample, charcoalR, charcoalG, charcoalB, 1.0);
                    }
                    if (active) {
                        const double glowDist = roundRectDistance(x, y, kScreen);
                        if (glowDist > 0.0 && glowDist < 2.4) {
                            const double t = 1.0 - glowDist / 2.4;
                            blendOver(sample, accentR, accentG, accentB, 0.42 * t * t);
                        }
                    }
                    if (roundRectDistance(x, y, kScreen) <= 0.0) {
                        blendOver(sample, accentR, accentG, accentB, 1.0);
                    }
                    if (roundRectDistance(x, y, kScreenHighlight) <= 0.0) {
                        blendOver(sample, brightR, brightG, brightB, 0.65);
                    }
                    if (roundRectDistance(x, y, kStand) <= 0.0) {
                        blendOver(sample, accentR, accentG, accentB, 1.0);
                    }
                    if (roundRectDistance(x, y, kBase) <= 0.0) {
                        blendOver(sample, accentR, accentG, accentB, 1.0);
                    }

                    accum.r += sample.r;
                    accum.g += sample.g;
                    accum.b += sample.b;
                    accum.a += sample.a;
                }
            }

            const double inv = 1.0 / static_cast<double>(kSubSamples * kSubSamples);
            const double premulR = accum.r * inv;
            const double premulG = accum.g * inv;
            const double premulB = accum.b * inv;
            const double alpha = accum.a * inv;

            uint8_t r = 0;
            uint8_t g = 0;
            uint8_t b = 0;
            uint8_t a = 0;
            if (alpha > 1e-6) {
                a = toByte(alpha);
                r = toByte(premulR / alpha);
                g = toByte(premulG / alpha);
                b = toByte(premulB / alpha);
            }

            const size_t offset = (static_cast<size_t>(py) * kIconSize + static_cast<size_t>(px)) * 4;
            pixels[offset + 0] = b;
            pixels[offset + 1] = g;
            pixels[offset + 2] = r;
            pixels[offset + 3] = a;

            if (a < 128) {
                maskBits[py * (kIconSize / 8) + (px >> 3)] |=
                    static_cast<BYTE>(0x80u >> (px & 7u));
            }
        }
    }

    HBITMAP maskBitmap = CreateBitmap(kIconSize, kIconSize, 1, 1, maskBits);
    if (!maskBitmap) {
        DeleteObject(colorBitmap);
        return nullptr;
    }

    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmMask = maskBitmap;
    iconInfo.hbmColor = colorBitmap;
    HICON icon = CreateIconIndirect(&iconInfo);

    DeleteObject(maskBitmap);
    DeleteObject(colorBitmap);
    return icon;
}

}  // namespace

struct TrayIcon::Impl {
    struct Status {
        int activeClients = 0;
        int maxClients = 0;
        std::string peersSummaryUtf8;
    };

    struct PendingNotification {
        std::wstring title;
        std::wstring body;
        bool warning = false;
    };

    std::mutex mutex;
    Status status;
    std::vector<PendingNotification> notifications;
    Callbacks callbacks;

    std::atomic<HWND> hwnd{nullptr};
    HICON iconIdle = nullptr;
    HICON iconActive = nullptr;
    bool iconAdded = false;
    UINT taskbarCreatedMessage = 0;

    static LRESULT CALLBACK wndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);

    void run(std::promise<bool>& ready, std::atomic<bool>& running);
    void destroyIcons();
    NOTIFYICONDATAW makeNotifyData();
    void addTrayIcon();
    void removeTrayIcon();
    void applyStatus();
    void showPendingNotification();
    void showContextMenu();
    void dispatchCommand(UINT command);
    void requestQuit();
    void clearPendingNotifications();
};

NOTIFYICONDATAW TrayIcon::Impl::makeNotifyData() {
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = hwnd.load(std::memory_order_acquire);
    nid.uID = kTrayIconId;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kMsgTrayCallback;

    int activeClients = 0;
    int maxClients = 0;
    std::string summaryUtf8;
    {
        std::lock_guard<std::mutex> lock(mutex);
        activeClients = status.activeClients;
        maxClients = status.maxClients;
        summaryUtf8 = status.peersSummaryUtf8;
    }

    HICON icon = iconIdle;
    if (activeClients > 0 && iconActive) {
        icon = iconActive;
    }
    if (!icon) icon = iconActive;
    nid.hIcon = icon;

    std::wstring tip;
    if (activeClients <= 0) {
        tip = L"CampusDesk 待机中 (0/" + std::to_wstring(maxClients) + L")";
    } else {
        tip = L"CampusDesk 远控中 (" + std::to_wstring(activeClients) + L"/" +
              std::to_wstring(maxClients) + L") " + utf8ToWide(summaryUtf8);
    }
    copyWideTrunc(nid.szTip, tip);
    return nid;
}

void TrayIcon::Impl::addTrayIcon() {
    if (hwnd.load(std::memory_order_acquire) == nullptr) return;
    NOTIFYICONDATAW nid = makeNotifyData();
    iconAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
}

void TrayIcon::Impl::removeTrayIcon() {
    if (!iconAdded) return;
    NOTIFYICONDATAW nid = makeNotifyData();
    Shell_NotifyIconW(NIM_DELETE, &nid);
    iconAdded = false;
}

void TrayIcon::Impl::applyStatus() {
    if (hwnd.load(std::memory_order_acquire) == nullptr) return;
    if (!iconAdded) {
        addTrayIcon();
        return;
    }
    NOTIFYICONDATAW nid = makeNotifyData();
    nid.uFlags = NIF_ICON | NIF_TIP;
    if (!Shell_NotifyIconW(NIM_MODIFY, &nid)) {
        iconAdded = Shell_NotifyIconW(NIM_ADD, &nid) != FALSE;
    }
}

void TrayIcon::Impl::showPendingNotification() {
    if (hwnd.load(std::memory_order_acquire) == nullptr) return;

    PendingNotification pending;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (notifications.empty()) return;
        pending = std::move(notifications.front());
        notifications.erase(notifications.begin());
    }

    if (!iconAdded) addTrayIcon();

    NOTIFYICONDATAW nid = makeNotifyData();
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = pending.warning ? NIIF_WARNING : NIIF_INFO;
    copyWideTrunc(nid.szInfoTitle, pending.title);
    copyWideTrunc(nid.szInfo, pending.body);
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayIcon::Impl::dispatchCommand(UINT command) {
    Callbacks cbs;
    {
        std::lock_guard<std::mutex> lock(mutex);
        cbs = callbacks;
    }
    switch (command) {
        case kMenuOpenDir:
            if (cbs.onOpenTransferDir) cbs.onOpenTransferDir();
            break;
        case kMenuDisconnect:
            if (cbs.onDisconnectAll) cbs.onDisconnectAll();
            break;
        case kMenuExit:
            if (cbs.onExitRequested) cbs.onExitRequested();
            break;
        default:
            break;
    }
}

void TrayIcon::Impl::showContextMenu() {
    HWND w = hwnd.load(std::memory_order_acquire);
    if (!w) return;

    int activeClients = 0;
    int maxClients = 0;
    std::string summaryUtf8;
    {
        std::lock_guard<std::mutex> lock(mutex);
        activeClients = status.activeClients;
        maxClients = status.maxClients;
        summaryUtf8 = status.peersSummaryUtf8;
    }

    std::wstring header = L"CampusDesk 运行中 · 在线 " + std::to_wstring(activeClients) + L"/" +
                          std::to_wstring(maxClients);
    const std::wstring summary = utf8ToWide(summaryUtf8);
    if (!summary.empty()) {
        header += L" · ";
        header += summary;
    }

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, header.c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuOpenDir, L"打开共享文件夹 (Downloads\\CampusDesk)");
    const UINT disconnectFlags = MF_STRING | (activeClients <= 0 ? MF_GRAYED : 0u);
    AppendMenuW(menu, disconnectFlags, kMenuDisconnect, L"断开全部远控连接");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kMenuExit, L"退出 CampusDesk");

    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(w);
    const int selected = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_NONOTIFY | TPM_RETURNCMD,
                                        pt.x, pt.y, 0, w, nullptr);
    PostMessageW(w, WM_NULL, 0, 0);
    DestroyMenu(menu);

    if (selected != 0) {
        dispatchCommand(static_cast<UINT>(selected));
    }
}

void TrayIcon::Impl::requestQuit() {
    if (HWND w = hwnd.load(std::memory_order_acquire)) {
        PostMessageW(w, WM_CLOSE, 0, 0);
    }
}

void TrayIcon::Impl::clearPendingNotifications() {
    std::lock_guard<std::mutex> lock(mutex);
    notifications.clear();
}

void TrayIcon::Impl::destroyIcons() {
    if (iconIdle) {
        DestroyIcon(iconIdle);
        iconIdle = nullptr;
    }
    if (iconActive) {
        DestroyIcon(iconActive);
        iconActive = nullptr;
    }
}

void TrayIcon::Impl::run(std::promise<bool>& ready, std::atomic<bool>& running) {
    bool signaled = false;
    const auto signal = [&](bool ok) {
        if (signaled) return;
        signaled = true;
        ready.set_value(ok);
    };

    HINSTANCE instance = GetModuleHandleW(nullptr);
    iconIdle = createMonitorIcon(false);
    iconActive = createMonitorIcon(true);

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = &TrayIcon::Impl::wndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kWindowClassName;

    const ATOM classAtom = RegisterClassExW(&wc);
    const DWORD classError = classAtom ? 0u : GetLastError();
    if (!classAtom && classError != ERROR_CLASS_ALREADY_EXISTS) {
        destroyIcons();
        signal(false);
        return;
    }
    const bool registeredClass = classAtom != 0;

    taskbarCreatedMessage = RegisterWindowMessageW(L"TaskbarCreated");

    HWND w = CreateWindowExW(0, kWindowClassName, kWindowTitle, WS_OVERLAPPED, 0, 0, 0, 0,
                             nullptr, nullptr, instance, this);
    if (!w) {
        destroyIcons();
        if (registeredClass) UnregisterClassW(kWindowClassName, instance);
        signal(false);
        return;
    }

    hwnd.store(w, std::memory_order_release);
    addTrayIcon();
    running.store(true, std::memory_order_relaxed);
    signal(true);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    removeTrayIcon();
    if (IsWindow(w)) DestroyWindow(w);
    hwnd.store(nullptr, std::memory_order_release);
    destroyIcons();
    if (registeredClass) UnregisterClassW(kWindowClassName, instance);
    running.store(false, std::memory_order_relaxed);
}

LRESULT CALLBACK TrayIcon::Impl::wndProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!self) return DefWindowProcW(hwnd, message, wParam, lParam);

    if (self->taskbarCreatedMessage != 0 && message == self->taskbarCreatedMessage) {
        self->iconAdded = false;
        self->addTrayIcon();
        return 0;
    }

    switch (message) {
        case kMsgTrayCallback: {
            const UINT event = static_cast<UINT>(LOWORD(static_cast<DWORD_PTR>(lParam)));
            if (event == WM_RBUTTONUP || event == WM_CONTEXTMENU || event == WM_LBUTTONUP) {
                self->showContextMenu();
            }
            return 0;
        }
        case kMsgStatusUpdate:
            self->applyStatus();
            return 0;
        case kMsgNotification:
            self->showPendingNotification();
            return 0;
        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            self->removeTrayIcon();
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, message, wParam, lParam);
    }
}

TrayIcon::TrayIcon() : m_impl(std::make_unique<Impl>()) {}

TrayIcon::~TrayIcon() {
    stop();
}

bool TrayIcon::start(int maxClients, Callbacks callbacks) {
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        if (m_running.load(std::memory_order_relaxed) || m_thread.joinable()) {
            return true;
        }
        m_impl->callbacks = std::move(callbacks);
        m_impl->status.activeClients = 0;
        m_impl->status.maxClients = maxClients < 0 ? 0 : maxClients;
        m_impl->status.peersSummaryUtf8.clear();
        m_impl->notifications.clear();
    }

    std::promise<bool> ready;
    std::future<bool> readyFuture = ready.get_future();
    try {
        m_thread = std::thread([this, &ready]() {
            try {
                m_impl->run(ready, m_running);
            } catch (...) {
                m_running.store(false, std::memory_order_relaxed);
                try {
                    ready.set_value(false);
                } catch (...) {
                }
            }
        });
    } catch (...) {
        return false;
    }

    bool ok = false;
    try {
        ok = readyFuture.get();
    } catch (...) {
        ok = false;
    }

    if (!ok) {
        if (m_thread.joinable()) m_thread.join();
        m_running.store(false, std::memory_order_relaxed);
        return false;
    }
    return true;
}

void TrayIcon::updateStatus(int activeClients, int maxClients,
                            const std::string& peersSummaryUtf8) {
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->status.activeClients = activeClients < 0 ? 0 : activeClients;
        m_impl->status.maxClients = maxClients < 0 ? 0 : maxClients;
        m_impl->status.peersSummaryUtf8 = peersSummaryUtf8;
    }
    if (HWND w = m_impl->hwnd.load(std::memory_order_acquire)) {
        PostMessageW(w, kMsgStatusUpdate, 0, 0);
    }
}

void TrayIcon::showNotification(const std::wstring& title, const std::wstring& body, bool warning) {
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        if (!m_running.load(std::memory_order_relaxed)) return;
        m_impl->notifications.push_back(Impl::PendingNotification{title, body, warning});
    }
    if (HWND w = m_impl->hwnd.load(std::memory_order_acquire)) {
        PostMessageW(w, kMsgNotification, 0, 0);
    }
}

void TrayIcon::stop() {
    if (m_thread.joinable()) {
        m_impl->requestQuit();
        m_thread.join();
    }
    m_running.store(false, std::memory_order_relaxed);
    m_impl->clearPendingNotifications();
}
