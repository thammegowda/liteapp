#include "liteapp/app/desktop.h"
#include "liteapp/process/child_groups.h"

#include <atomic>
#include <optional>
#include <thread>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "liteapp/platform/openers.h"
#include "liteapp/platform/webview_window.h"

namespace liteapp {
namespace {

bool local_display() {
    if (platform::environment("SSH_CONNECTION") || platform::environment("SSH_TTY")) return false;
#if defined(__linux__)
    return platform::environment("DISPLAY") || platform::environment("WAYLAND_DISPLAY");
#else
    return true;
#endif
}

// Ctrl-C and termination requests. On POSIX the constructor blocks the signals in the calling thread, so threads
// started afterwards inherit the mask; watch() then receives them on a helper thread, which calls `on_signal` once.
// The destructor stops watching and restores the mask.
class StopSignals {
public:
    StopSignals(const StopSignals&) = delete;
    StopSignals& operator=(const StopSignals&) = delete;

#if defined(_WIN32)
    StopSignals() {
        state_.store(WAITING);
        registered_ = SetConsoleCtrlHandler(&StopSignals::request, TRUE) != FALSE;
    }
    ~StopSignals() {
        if (watcher_.joinable()) {
            int waiting = WAITING;
            state_.compare_exchange_strong(waiting, CANCELLED);
            state_.notify_all();
            watcher_.join();
        }
        if (registered_) SetConsoleCtrlHandler(&StopSignals::request, FALSE);
    }
    void watch(std::function<void()> on_signal) {
        watcher_ = std::thread([on_signal = std::move(on_signal)] {
            state_.wait(WAITING);
            if (state_ == REQUESTED) on_signal();
        });
    }

private:
    enum : int { WAITING, REQUESTED, CANCELLED };
    static BOOL WINAPI request(DWORD event) {
        if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT && event != CTRL_CLOSE_EVENT &&
            event != CTRL_LOGOFF_EVENT && event != CTRL_SHUTDOWN_EVENT)
            return FALSE;
        int waiting = WAITING;
        state_.compare_exchange_strong(waiting, REQUESTED);
        state_.notify_all();
        return TRUE;
    }
    bool registered_{false};
    static inline std::atomic<int> state_{WAITING};
#else
    StopSignals() {
        sigemptyset(&signals_);
        sigaddset(&signals_, SIGINT);
        sigaddset(&signals_, SIGTERM);
        sigaddset(&signals_, SIGHUP);
        ::pthread_sigmask(SIG_BLOCK, &signals_, &previous_);
    }
    ~StopSignals() {
        if (watcher_.joinable()) {
            // A thread-directed SIGTERM stays pending until the watcher's sigwait takes it.
            cancelled_ = true;
            ::pthread_kill(watcher_.native_handle(), SIGTERM);
            watcher_.join();
        }
        if (stopper_.joinable()) stopper_.join();
        ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }
    void watch(std::function<void()> on_signal) {
        watcher_ = std::thread([this, on_signal = std::move(on_signal)] {
            bool stopping = false;
            for (;;) {
                int received = 0;
                if (::sigwait(&signals_, &received) != 0) break;
                if (cancelled_) break;
                // A second signal exits at once; still stop child process groups, which destructors would have.
                if (stopping) {
                    process::kill_child_groups();
                    ::_exit(128 + received);
                }
                stopping = true;
                stopper_ = std::thread(on_signal);
            }
        });
    }

private:
    sigset_t signals_{};
    sigset_t previous_{};
    std::atomic<bool> cancelled_{false};
    std::thread stopper_;
#endif
    std::thread watcher_;
};

}  // namespace

Result<void> run_desktop_application(HttpServer& server, DesktopApplicationOptions options) {
    if (options.app_id.empty() || options.title.empty()) {
        return std::unexpected(Error{"invalid_application", "desktop application ID and title must not be empty"});
    }
    const bool show = !options.development && options.open_window && local_display();
    const bool window = show && platform::webview_window_supported();
    std::atomic_bool stop_started{false};
    std::optional<StopSignals> signals;
#if defined(_WIN32)
    // Keep a console-control watcher even when WebView2 is attempted: a failed window launch falls back to the
    // headless server and still needs a way to stop it.
    signals.emplace();
#else
    if (!window) signals.emplace();
#endif
    const auto port = server.bind();
    if (!port) return std::unexpected(port.error());
    auto running = server.start();
    if (!running) return std::unexpected(running.error());
    const auto stop = [&server, &options, &stop_started] {
        if (stop_started.exchange(true)) return;
        if (options.on_stopping) options.on_stopping();
        server.stop();
    };
    if (signals) signals->watch(stop);
    if (options.on_started) options.on_started();
    const auto launch_url = server.local_launch_url(*port);
    if (options.on_ready) options.on_ready(launch_url);

    if (window) {
        const auto opened = platform::run_webview_window({
            .app_id = std::move(options.app_id),
            .title = std::move(options.title),
            .launch_url = launch_url,
            .allowed_origin = "http://127.0.0.1:" + std::to_string(*port),
            .profile_directory = std::move(options.profile_directory),
            .width = options.width,
            .height = options.height,
            .minimum_width = options.minimum_width,
            .minimum_height = options.minimum_height,
        });
        if (opened) stop();
        else if (options.on_open_failed) options.on_open_failed(opened.error());
    } else if (show) {
        if (const auto opened = platform::open_url(launch_url); !opened && options.on_open_failed) {
            options.on_open_failed(opened.error());
        }
    }
    // Returns when the server stops: after a stop signal or window close, or when the application stops it.
    return running->wait();
}

}  // namespace liteapp
