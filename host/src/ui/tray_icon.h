#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class TrayIcon {
public:
    struct Callbacks {
        std::function<void()> onOpenTransferDir;
        std::function<void()> onDisconnectAll;
        std::function<void()> onExitRequested;
    };

    TrayIcon();
    ~TrayIcon();
    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    // Starts the background Win32 tray message-pump thread and adds the taskbar tray icon.
    bool start(int maxClients, Callbacks callbacks);

    // Updates tooltip and switches icon between idle (blue) and active (terracotta) states.
    // Thread-safe; safe to call from any thread.
    void updateStatus(int activeClients, int maxClients, const std::string& peersSummaryUtf8);

    // Displays a non-blocking Win32 balloon notification from the persistent tray icon.
    // Thread-safe; safe to call from any thread.
    void showNotification(const std::wstring& title, const std::wstring& body, bool warning = false);

    bool isRunning() const { return m_running.load(std::memory_order_relaxed); }

    // Removes the tray icon, exits the Win32 message loop, and joins the UI thread.
    void stop();

private:
    struct Impl;

    std::unique_ptr<Impl> m_impl;
    std::atomic<bool> m_running{false};
    std::thread m_thread;
};
