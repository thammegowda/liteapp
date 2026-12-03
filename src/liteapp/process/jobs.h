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
#include <utility>
#include <vector>

namespace liteapp::process {

using JobId = std::int64_t;

struct JobOptions {
    std::size_t max_running_jobs{64};
    // Exited jobs (and their logs) kept for reading; older ones are evicted first.
    std::size_t max_exited_jobs{16};
    // A job whose combined output passes this size is stopped and reported with log_limit.
    std::uint64_t max_log_bytes{64U * 1024U * 1024U};
    // SIGTERM-to-SIGKILL grace for stop(); stop_all() and destruction wait at most 500 ms.
    std::chrono::milliseconds stop_grace{2000};
};

struct JobSpec {
    std::vector<std::string> arguments{};
    // Relative to the Jobs directory, or absolute; empty runs in the Jobs directory.
    std::filesystem::path directory{};
    // Added to, or replacing, the inherited environment.
    std::vector<std::pair<std::string, std::string>> environment{};
    // Connects stdin for write_input(); otherwise stdin is /dev/null.
    bool interactive{false};
};

struct JobStatus {
    JobId id{0};
    std::vector<std::string> arguments;
    std::optional<int> exit_code; // empty while running; 128 + signal when killed
    std::uint64_t log_bytes{0};
    std::filesystem::path log_path;
    bool log_limit{false};

    [[nodiscard]] bool running() const noexcept { return !exit_code; }
};

struct ReadOptions {
    std::uint64_t offset{0};
    std::size_t max_bytes{4096}; // at most 65536
    // Waits up to this long (at most 300 s) for output past offset or for the job to exit.
    std::chrono::milliseconds wait{0};
};

struct JobOutput {
    JobStatus job;
    std::string text;
    std::uint64_t next_offset{0};
};

// Runs commands in their own process groups with combined stdout/stderr in private log files. Destruction stops every
// job (SIGTERM, then SIGKILL) and removes the logs; forced exits are covered by child_groups.h. open() also stops jobs
// left behind by a crashed or SIGKILLed process. The base class reports "unsupported" (non-POSIX platforms).
class Jobs {
public:
    // Marks a caller blocked on a job, so yield_foreground() (e.g. a Ctrl-B key) can release it while the job keeps
    // running in the background.
    class ForegroundWait {
    public:
        explicit ForegroundWait(Jobs& jobs) noexcept : jobs_(&jobs), generation_(jobs.begin_foreground_wait()) {}
        ~ForegroundWait() { jobs_->end_foreground_wait(); }
        ForegroundWait(const ForegroundWait&) = delete;
        ForegroundWait& operator=(const ForegroundWait&) = delete;

        [[nodiscard]] bool yielded() const noexcept { return jobs_->yield_generation() != generation_; }

    private:
        Jobs* jobs_;
        std::uint64_t generation_;
    };

    static Result<std::unique_ptr<Jobs>> open(const std::filesystem::path& directory, JobOptions options = {});
    Jobs() = default;
    virtual ~Jobs() = default;
    Jobs(const Jobs&) = delete;
    Jobs& operator=(const Jobs&) = delete;

    virtual Result<JobId> start(const JobSpec& spec);
    virtual Result<JobOutput> read_output(JobId id, ReadOptions options = {}, std::stop_token stop = {});
    virtual Result<void> write_input(JobId id, std::string_view text);
    // Error code "closed" when the job has already exited.
    virtual Result<void> stop(JobId id);
    virtual Result<std::vector<JobStatus>> list();
    virtual void stop_all();

    // Releases every active ForegroundWait. Re-entrant; returns false when nothing was waiting.
    bool yield_foreground() noexcept;

private:
    std::uint64_t begin_foreground_wait() noexcept;
    void end_foreground_wait() noexcept;
    [[nodiscard]] std::uint64_t yield_generation() const noexcept;

    std::atomic<std::uint64_t> yield_generation_{0};
    std::atomic<std::size_t> foreground_waits_{0};
};

} // namespace liteapp::process
