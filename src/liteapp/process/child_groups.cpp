#include "liteapp/process/child_groups.h"

#include <array>
#include <atomic>

#if defined(__unix__) || defined(__APPLE__)
#include <signal.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <libproc.h>
#else
#include <fstream>
#include <sstream>
#include <string>
#endif
#endif

namespace liteapp::process {

#if defined(__unix__) || defined(__APPLE__)
namespace {

// Fixed slots of lock-free atomics, so the signal handler can read them without locks or allocation.
constexpr std::size_t MAX_GROUPS = 1024;
constinit std::array<std::atomic<int>, MAX_GROUPS> groups{};
constinit std::atomic<unsigned int> active_scans{0};
static_assert(std::atomic<int>::is_always_lock_free);
static_assert(std::atomic<unsigned int>::is_always_lock_free);

void on_fatal_signal(int signal) {
    kill_child_groups();
    ::signal(signal, SIG_DFL);
    ::raise(signal);
}

} // namespace

void register_child_group(int pgid) noexcept {
    if (pgid <= 1) return;
    for (auto& slot : groups) {
        int empty = 0;
        if (slot.compare_exchange_strong(empty, pgid)) return;
    }
}

void unregister_child_group(int pgid) noexcept {
    if (pgid <= 1) return;
    for (auto& slot : groups) {
        int expected = pgid;
        if (slot.compare_exchange_strong(expected, 0)) {
            // A scan that already observed this ID must finish before its leader can be reaped
            // and the process-group ID reused.
            while (active_scans.load() != 0) {}
            return;
        }
    }
}

void kill_child_groups() noexcept {
    active_scans.fetch_add(1);
    for (auto& slot : groups) {
        const auto pgid = slot.load();
        if (pgid > 1) ::kill(-pgid, SIGKILL);
    }
    active_scans.fetch_sub(1);
}

void kill_child_groups_on_fatal_signals() noexcept {
    for (const auto signal : {SIGINT, SIGTERM, SIGHUP, SIGQUIT}) {
        struct sigaction current{};
        if (::sigaction(signal, nullptr, &current) < 0 || current.sa_handler != SIG_DFL) continue;
        struct sigaction handler{};
        handler.sa_handler = on_fatal_signal;
        sigemptyset(&handler.sa_mask);
        ::sigaction(signal, &handler, nullptr);
    }
}

std::optional<std::uint64_t> start_time(int pid) noexcept {
    if (pid <= 1) return std::nullopt;
#if defined(__APPLE__)
    proc_bsdinfo info{};
    if (::proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != static_cast<int>(sizeof(info)))
        return std::nullopt;
    return static_cast<std::uint64_t>(info.pbi_start_tvsec) * 1000000U + info.pbi_start_tvusec;
#else
    try {
        std::ifstream input("/proc/" + std::to_string(pid) + "/stat");
        std::string stat((std::istreambuf_iterator<char>(input)), {});
        // Field 22 (starttime) follows the parenthesized command name, which may itself contain spaces.
        const auto close = stat.rfind(')');
        if (close == std::string::npos) return std::nullopt;
        std::istringstream fields(stat.substr(close + 2));
        std::string field;
        for (int index = 3; index <= 22; ++index)
            if (!(fields >> field)) return std::nullopt;
        return std::stoull(field);
    } catch (...) {
        return std::nullopt;
    }
#endif
}

#else

void register_child_group(int) noexcept {}
void unregister_child_group(int) noexcept {}
void kill_child_groups() noexcept {}
void kill_child_groups_on_fatal_signals() noexcept {}
std::optional<std::uint64_t> start_time(int) noexcept { return std::nullopt; }

#endif

} // namespace liteapp::process
