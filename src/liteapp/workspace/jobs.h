#pragma once

#include "liteapp/core/result.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace liteapp::workspace {

struct JobOptions {
    std::size_t max_running_jobs{64};
    std::size_t max_exited_jobs{16};
    std::uint64_t max_log_bytes{64U * 1024U * 1024U};
    std::chrono::milliseconds stop_grace{2000};
};

struct JobOutput {
    std::int64_t id;
    std::vector<std::string> arguments;
    std::string output;
    std::uint64_t next_offset;
    std::uint64_t total_bytes;
    std::filesystem::path log_path;
    std::optional<int> exit_code;
    bool log_limit{false};
};

// Owns commands and their private logs for its lifetime. open() selects the native implementation.
// The default implementation reports "unsupported"; the POSIX implementation stops and reaps jobs on destruction.
class Jobs {
public:
    class ForegroundWait {
    public:
        explicit ForegroundWait(Jobs& jobs) noexcept : jobs_(&jobs), generation_(jobs.begin_foreground_wait()) {}
        ~ForegroundWait() {
            if (jobs_) jobs_->end_foreground_wait();
        }
        ForegroundWait(const ForegroundWait&) = delete;
        ForegroundWait& operator=(const ForegroundWait&) = delete;

        [[nodiscard]] bool yielded() const noexcept { return jobs_->yield_generation() != generation_; }

    private:
        Jobs* jobs_;
        std::uint64_t generation_;
    };

    Jobs() = default;
    static Result<std::unique_ptr<Jobs>> open(const std::filesystem::path& directory, JobOptions options = {});
    virtual ~Jobs() = default;
    Jobs(const Jobs&) = delete;
    Jobs& operator=(const Jobs&) = delete;

    virtual Result<std::int64_t> start(const std::vector<std::string>& arguments, bool interactive = false);
    virtual Result<JobOutput> output(std::int64_t id, std::uint64_t offset, std::size_t max_bytes,
                                     std::chrono::milliseconds wait, std::stop_token stop = {});
    virtual Result<void> input(std::int64_t id, std::string_view text);
    virtual Result<void> stop(std::int64_t id);
    virtual Result<std::vector<JobOutput>> list();
    virtual void close_all();

    // Re-entrant signal to yield active foreground waits (e.g. Ctrl-B) without stopping running processes.
    // Returns true if at least one foreground wait was active.
    bool yield() noexcept;
    [[nodiscard]] std::uint64_t yield_generation() const noexcept;

private:
    std::uint64_t begin_foreground_wait() noexcept;
    void end_foreground_wait() noexcept;

    std::atomic<std::uint64_t> yield_generation_{0};
    std::atomic<std::size_t> foreground_waits_{0};
};

} // namespace liteapp::workspace
