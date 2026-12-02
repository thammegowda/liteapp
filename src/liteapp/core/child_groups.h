#pragma once

#include <cstdint>
#include <optional>

namespace liteapp {

// Process groups of child commands that must not outlive this process. Normal shutdown stops them through their
// owners' destructors; kill_child_groups() covers exits that skip destructors (a second Ctrl-C, a fatal signal).
// No-ops on platforms without process groups.
void register_child_group(int pgid) noexcept;
// Call before reaping the group leader: once reaped, the group ID may be reused by an unrelated process.
void unregister_child_group(int pgid) noexcept;
// Sends SIGKILL to every registered group. Async-signal-safe.
void kill_child_groups() noexcept;
// On SIGINT, SIGTERM, SIGHUP and SIGQUIT whose disposition is still the default, kills the registered groups and
// then dies from the same signal. Signals the application already handles are left alone.
void kill_child_groups_on_fatal_signals() noexcept;

// An identifier for when a process started, used to tell a live process from a later one that reused its PID.
std::optional<std::uint64_t> process_start_time(int pid) noexcept;

} // namespace liteapp
