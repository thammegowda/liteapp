#include "liteapp/workspace/terminal.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <string>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif
#define LITEAPP_TERMINAL_POSIX 1
#include "liteapp/core/posix.h"
extern char** environ;
#endif

namespace liteapp::workspace {

struct Terminals::Pty {
    int fd{-1};
    int pid{-1};
    std::mutex write_mutex;
};

struct Terminals::Reader {
    std::shared_ptr<std::atomic<bool>> finished;
    std::jthread thread;
};

#if defined(LITEAPP_TERMINAL_POSIX)
namespace {

constexpr std::size_t MAX_INPUT_BYTES = 64U * 1024U;
constexpr auto INPUT_TIMEOUT = std::chrono::seconds{2};

winsize window(TerminalSize size) {
    return {.ws_row = static_cast<unsigned short>(std::clamp(size.rows, 2, 500)),
            .ws_col = static_cast<unsigned short>(std::clamp(size.columns, 2, 1000)),
            .ws_xpixel = 0,
            .ws_ypixel = 0};
}

}  // namespace
#endif

Terminals::Terminals(std::filesystem::path directory) : directory_(std::move(directory)) {}

Terminals::~Terminals() { close_all(); }

std::shared_ptr<Terminals::Pty> Terminals::find(std::int64_t id) {
    const std::lock_guard lock(mutex_);
    const auto found = terminals_.find(id);
    return found == terminals_.end() ? nullptr : found->second;
}

#if defined(LITEAPP_TERMINAL_POSIX)

namespace {

// The shell may not have called setsid() yet, so signal both the leader and its process group.
void signal_terminal(pid_t pid, int signal) {
    ::kill(pid, signal);
    ::kill(-pid, signal);
}

} // namespace

Result<std::int64_t> Terminals::open(TerminalSize size, TerminalCallbacks callbacks) {
    std::vector<std::unique_ptr<Reader>> finished;
    {
        const std::lock_guard lock(mutex_);
        for (auto it = readers_.begin(); it != readers_.end();) {
            if ((*it)->finished->load()) {
                finished.push_back(std::move(*it));
                it = readers_.erase(it);
            } else {
                ++it;
            }
        }
    }
    finished.clear();

    auto dimensions = window(size);
    // Everything the child needs is prepared before fork: only async-signal-safe calls may follow it.
    const char* shell = std::getenv("SHELL");
    const std::string program = shell && *shell && ::access(shell, X_OK) == 0 ? shell : "/bin/sh";
    std::vector<std::string> environment{"TERM=xterm-256color", "COLORTERM=truecolor"};
    for (char** entry = environ; *entry; ++entry) {
        const std::string_view value(*entry);
        if (!value.starts_with("TERM=") && !value.starts_with("COLORTERM=")) environment.emplace_back(value);
    }
    std::vector<char*> envp;
    for (auto& value : environment) envp.push_back(value.data());
    envp.push_back(nullptr);
    const std::string directory = directory_.string();
    char* argv[] = {const_cast<char*>(program.c_str()), nullptr};
    auto pty = std::make_shared<Pty>();
    std::unique_lock registry(mutex_);
    if (stopping_) return std::unexpected(Error{"closed", "terminals are shutting down"});
    pty->pid = ::forkpty(&pty->fd, nullptr, nullptr, &dimensions);
    if (pty->pid < 0) return std::unexpected(Error{"io", "cannot open a pseudo-terminal"});
    if (pty->pid == 0) {
        posix::reset_child_signals();
        if (::chdir(directory.c_str()) < 0) ::_exit(126);
        ::execve(program.c_str(), argv, envp.data());
        ::_exit(127);
    }
    ::fcntl(pty->fd, F_SETFD, FD_CLOEXEC);
    const auto flags = ::fcntl(pty->fd, F_GETFL);
    if (flags < 0 || ::fcntl(pty->fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        ::kill(pty->pid, SIGHUP);
        ::waitpid(pty->pid, nullptr, 0);
        ::close(std::exchange(pty->fd, -1));
        return std::unexpected(Error{"io", "cannot configure pseudo-terminal input"});
    }
    const auto id = ++next_id_;
    terminals_[id] = pty;
    auto finished_flag = std::make_shared<std::atomic<bool>>(false);
    auto reader = std::make_unique<Reader>();
    reader->finished = finished_flag;
    reader->thread = std::jthread([this, id, pty, callbacks = std::move(callbacks), finished_flag] {
        std::array<char, 16384> buffer{};
        while (!stopping_ && (!callbacks.active || callbacks.active())) {
            pollfd ready{.fd = pty->fd, .events = POLLIN, .revents = 0};
            const auto polled = ::poll(&ready, 1, 100);
            if (polled < 0 && errno != EINTR) break;
            if (polled <= 0) continue;
            const auto count = ::read(pty->fd, buffer.data(), buffer.size());
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) continue;
            if (count <= 0) break;
            if (callbacks.output && !callbacks.output({buffer.data(), static_cast<std::size_t>(count)})) break;
        }
        // Close the master first: on macOS an exiting session leader blocks until its terminal output drains, so
        // waiting before the close can hang forever.
        {
            const std::lock_guard writer(pty->write_mutex);
            ::close(std::exchange(pty->fd, -1));
        }
        signal_terminal(pty->pid, SIGHUP);
        // Reap and unregister under the registry lock so close_all() never signals a reused PID.
        int status = 0;
        pid_t reaped = 0;
        const auto kill_after = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        bool killed = false;
        for (;;) {
            {
                const std::lock_guard lock(mutex_);
                reaped = ::waitpid(pty->pid, &status, WNOHANG);
                if (reaped < 0 && errno == EINTR) continue;
                if (reaped != 0) {
                    terminals_.erase(id);
                    break;
                }
            }
            if (!killed && std::chrono::steady_clock::now() >= kill_after) {
                signal_terminal(pty->pid, SIGKILL);
                killed = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (callbacks.exited) callbacks.exited(reaped < 0 ? -1 : WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        finished_flag->store(true);
    });
    readers_.push_back(std::move(reader));
    return id;
}

Result<void> Terminals::write(
    std::int64_t id, std::string_view data, const std::function<bool()>& cancelled) {
    if (data.size() > MAX_INPUT_BYTES)
        return std::unexpected(Error{"too_large", "terminal input exceeds 65536 bytes"});
    auto pty = find(id);
    if (!pty) return std::unexpected(Error{"closed", "terminal is closed"});
    const std::lock_guard lock(pty->write_mutex);
    if (pty->fd < 0) return std::unexpected(Error{"closed", "terminal is closed"});
    const auto deadline = std::chrono::steady_clock::now() + INPUT_TIMEOUT;
    while (!data.empty()) {
        if (cancelled && cancelled()) return std::unexpected(Error{"cancelled", "terminal input was cancelled"});
        const auto count = ::write(pty->fd, data.data(), data.size());
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining <= std::chrono::milliseconds::zero())
                return std::unexpected(Error{"timeout", "terminal input timed out"});
            pollfd ready{.fd = pty->fd, .events = POLLOUT, .revents = 0};
            const auto wait = ::poll(
                &ready, 1, static_cast<int>(std::min(remaining, std::chrono::milliseconds{100}).count()));
            if (wait < 0 && errno != EINTR) return std::unexpected(Error{"closed", "terminal is closed"});
            if (ready.revents & (POLLERR | POLLHUP | POLLNVAL))
                return std::unexpected(Error{"closed", "terminal is closed"});
            continue;
        }
        if (count <= 0) return std::unexpected(Error{"closed", "terminal is closed"});
        data.remove_prefix(static_cast<std::size_t>(count));
    }
    return {};
}

Result<void> Terminals::resize(std::int64_t id, TerminalSize size) {
    auto pty = find(id);
    if (!pty) return std::unexpected(Error{"closed", "terminal is closed"});
    auto dimensions = window(size);
    const std::lock_guard lock(pty->write_mutex);
    if (pty->fd >= 0) ::ioctl(pty->fd, TIOCSWINSZ, &dimensions);
    return {};
}

void Terminals::close_all() {
    std::vector<std::unique_ptr<Reader>> readers;
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        for (const auto& [id, pty] : terminals_) signal_terminal(pty->pid, SIGHUP);
        readers.swap(readers_);
    }
    readers.clear();
}

#else

Result<std::int64_t> Terminals::open(TerminalSize, TerminalCallbacks) {
    return std::unexpected(Error{"unsupported", "terminals require POSIX pseudo-terminals"});
}
Result<void> Terminals::write(std::int64_t, std::string_view, const std::function<bool()>&) {
    return std::unexpected(Error{"unsupported", "terminals require POSIX pseudo-terminals"});
}
Result<void> Terminals::resize(std::int64_t, TerminalSize) {
    return std::unexpected(Error{"unsupported", "terminals require POSIX pseudo-terminals"});
}
void Terminals::close_all() {}

#endif

}  // namespace liteapp::workspace
