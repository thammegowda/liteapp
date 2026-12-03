#include "liteapp/process/jobs.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include "liteapp/process/child_groups.h"
#include "liteapp/core/posix.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
#endif

namespace liteapp::process {
namespace {

std::unexpected<Error> unsupported() { return std::unexpected(Error{"unsupported", "jobs require POSIX"}); }

} // namespace

Result<JobId> Jobs::start(const JobSpec&) { return unsupported(); }
Result<JobOutput> Jobs::read_output(JobId, ReadOptions, std::stop_token) { return unsupported(); }
Result<void> Jobs::write_input(JobId, std::string_view) { return unsupported(); }
Result<void> Jobs::stop(JobId) { return unsupported(); }
Result<std::vector<JobStatus>> Jobs::list() { return unsupported(); }
void Jobs::stop_all() {}

bool Jobs::yield_foreground() noexcept {
    if (foreground_waits_.load(std::memory_order_acquire) == 0) return false;
    yield_generation_.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

std::uint64_t Jobs::yield_generation() const noexcept { return yield_generation_.load(std::memory_order_acquire); }

std::uint64_t Jobs::begin_foreground_wait() noexcept {
    foreground_waits_.fetch_add(1, std::memory_order_acq_rel);
    return yield_generation_.load(std::memory_order_acquire);
}

void Jobs::end_foreground_wait() noexcept { foreground_waits_.fetch_sub(1, std::memory_order_acq_rel); }

} // namespace liteapp::process

#if defined(__unix__) || defined(__APPLE__)

namespace liteapp::process {
namespace {

std::unexpected<Error> failure(std::string code, std::string message) {
    return std::unexpected(Error{std::move(code), std::move(message)});
}

std::unexpected<Error> io_error(std::string operation) {
    return failure("io", std::move(operation) + ": " + std::strerror(errno));
}

struct OutputCaptureState {
    std::atomic<bool> log_limit{false};
    std::mutex mutex;
    std::optional<Error> error;
};

void capture_output(std::stop_token stop, posix::FileDescriptor output, int log, pid_t pid, std::uint64_t max_bytes,
                    const std::shared_ptr<OutputCaptureState>& state) {
    const auto fail = [&](std::string operation) {
        const auto error = io_error(std::move(operation)).error();
        {
            const std::lock_guard lock(state->mutex);
            if (!state->error) state->error = error;
        }
        ::kill(-pid, SIGKILL);
    };
    std::uint64_t total = 0;
    std::array<char, 16384> buffer{};
    for (;;) {
        pollfd ready{.fd = output.get(), .events = POLLIN, .revents = 0};
        const auto polled = ::poll(&ready, 1, 100);
        if (polled < 0) {
            if (errno == EINTR) continue;
            fail("poll job output");
            return;
        }
        if (polled == 0) {
            if (stop.stop_requested()) return;
            continue;
        }
        const auto count = ::read(output.get(), buffer.data(), buffer.size());
        if (count < 0) {
            if (errno == EINTR) continue;
            fail("read job output");
            return;
        }
        if (count == 0) return;
        const auto available = static_cast<std::uint64_t>(count);
        const auto accepted = static_cast<std::size_t>(std::min(max_bytes - total, available));
        for (std::size_t offset = 0; offset < accepted;) {
            const auto written = ::write(log, buffer.data() + offset, accepted - offset);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) {
                fail("write job log");
                return;
            }
            offset += static_cast<std::size_t>(written);
        }
        total += accepted;
        if (accepted < static_cast<std::size_t>(count)) {
            state->log_limit.store(true);
            ::kill(-pid, SIGKILL);
            return;
        }
    }
}

constexpr std::string_view LOG_DIRECTORY_PREFIX = "liteapp-jobs-";

// "<pid> <start time>": identifies a live process even after its PID could have been reused.
std::string process_record(pid_t pid) {
    const auto started = start_time(pid);
    return std::to_string(pid) + ' ' + (started ? std::to_string(*started) : std::string("0")) + '\n';
}

bool write_record(const std::filesystem::path& path, const std::string& text) {
    posix::FileDescriptor file(::open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600));
    return file && ::write(file.get(), text.data(), text.size()) == static_cast<ssize_t>(text.size());
}

// The process a record names, if that exact process (same PID and start time) is still running.
std::optional<pid_t> live_process(int directory, const char* name) {
    posix::FileDescriptor file(::openat(directory, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (!file) return std::nullopt;
    char text[64]{};
    if (::read(file.get(), text, sizeof(text) - 1) <= 0) return std::nullopt;
    long long pid = 0;
    unsigned long long started = 0;
    if (std::sscanf(text, "%lld %llu", &pid, &started) != 2 || pid <= 1 || !started) return std::nullopt;
    const auto now = start_time(static_cast<int>(pid));
    if (!now || *now != started) return std::nullopt;
    return static_cast<pid_t>(pid);
}

// Log directories of processes that died without cleaning up (SIGKILL, a crash): kills their recorded job groups and
// removes the directory. Only this user's directories with an owner record are touched; a directory whose owner is
// still running, or whose record is missing (being created, or from an older version), is left alone.
void sweep_abandoned(const std::filesystem::path& temp) {
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(temp, error)) {
        const auto name = entry.path().filename().string();
        if (!name.starts_with(LOG_DIRECTORY_PREFIX)) continue;
        struct stat info{};
        if (::lstat(entry.path().c_str(), &info) < 0 || !S_ISDIR(info.st_mode) || info.st_uid != ::getuid()) continue;
        posix::FileDescriptor directory(::open(entry.path().c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!directory || ::faccessat(directory.get(), "owner", F_OK, AT_SYMLINK_NOFOLLOW) < 0) continue;
        if (live_process(directory.get(), "owner")) continue;
        const auto duplicate = ::fcntl(directory.get(), F_DUPFD_CLOEXEC, 0);
        auto* raw = duplicate < 0 ? nullptr : ::fdopendir(duplicate);
        if (!raw) {
            if (duplicate >= 0) ::close(duplicate);
            continue;
        }
        std::vector<std::string> files;
        while (const auto* item = ::readdir(raw)) {
            const std::string file = item->d_name;
            if (file == "." || file == "..") continue;
            if (file.ends_with(".job"))
                if (const auto leader = live_process(directory.get(), file.c_str())) ::kill(-*leader, SIGKILL);
            files.push_back(file);
        }
        ::closedir(raw);
        for (const auto& file : files) ::unlinkat(directory.get(), file.c_str(), 0);
        ::rmdir(entry.path().c_str());
    }
}

class PosixJobs final : public Jobs {
public:
    static Result<std::unique_ptr<Jobs>> create(const std::filesystem::path& directory, JobOptions options);
    ~PosixJobs() override;

    Result<JobId> start(const JobSpec& spec) override;
    Result<JobOutput> read_output(JobId id, ReadOptions options, std::stop_token stop) override;
    Result<void> write_input(JobId id, std::string_view text) override;
    Result<void> stop(JobId id) override;
    Result<std::vector<JobStatus>> list() override;
    void stop_all() override;

private:
    struct Job {
        pid_t pid{-1};
        std::vector<std::string> arguments;
        posix::FileDescriptor log;
        posix::FileDescriptor input;
        std::filesystem::path path;
        std::optional<int> exit_code;
        bool log_limit{false};
        std::uint64_t exit_order{0};
        std::shared_ptr<OutputCaptureState> capture;
        std::jthread output;
    };

    Result<std::uint64_t> log_size(const Job& job) const;
    Result<JobStatus> status(JobId id, const Job& job) const;
    static bool leader_exited(const Job& job);
    Result<void> reap(Job& job);
    std::filesystem::path record_path(const Job& job) const;
    Result<void> refresh(Job& job);
    void prune_exited(JobId keep_id = 0);

    JobOptions options_;
    posix::FileDescriptor directory_;
    std::filesystem::path logs_;
    std::map<JobId, Job> jobs_;
    JobId next_id_{0};
    std::uint64_t next_exit_order_{0};
    std::mutex mutex_;
};

Result<std::uint64_t> PosixJobs::log_size(const Job& job) const {
    struct stat info{};
    if (::fstat(job.log.get(), &info) < 0) return io_error("stat job log");
    return static_cast<std::uint64_t>(std::max<off_t>(info.st_size, 0));
}

Result<JobStatus> PosixJobs::status(JobId id, const Job& job) const {
    auto size = log_size(job);
    if (!size) return std::unexpected(size.error());
    return JobStatus{id, job.arguments, job.exit_code, *size, job.path, job.log_limit};
}

bool PosixJobs::leader_exited(const Job& job) {
    siginfo_t info{};
    return ::waitid(P_PID, static_cast<id_t>(job.pid), &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid != 0;
}

std::filesystem::path PosixJobs::record_path(const Job& job) const {
    return logs_ / (job.path.stem().string() + ".job");
}

// Kills whatever remains of the job's group, then reaps the leader. The unreaped leader reserves the group ID, so the
// kill cannot reach an unrelated group; the group is unregistered before the reap for the same reason.
Result<void> PosixJobs::reap(Job& job) {
    // macOS may report EPERM when the only remaining group member is the exited leader.
    if (::kill(-job.pid, SIGKILL) < 0 && errno != ESRCH && errno != EPERM) return io_error("stop job");
    unregister_child_group(job.pid);
    int status = 0;
    while (::waitpid(job.pid, &status, 0) < 0) {
        if (errno != EINTR) return io_error("reap job");
    }
    if (job.output.joinable()) {
        job.output.request_stop();
        job.output.join();
    }
    if (job.capture) job.log_limit = job.capture->log_limit.load();
    ::unlink(record_path(job).c_str());
    job.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    job.exit_order = ++next_exit_order_;
    job.input.reset();
    return {};
}

Result<void> PosixJobs::refresh(Job& job) {
    if (job.capture) {
        std::optional<Error> capture_error;
        {
            const std::lock_guard lock(job.capture->mutex);
            capture_error = job.capture->error;
        }
        if (capture_error) {
            if (!job.exit_code) {
                if (auto reaped = reap(job); !reaped) return std::unexpected(reaped.error());
            }
            return std::unexpected(*capture_error);
        }
        if (job.capture->log_limit.load()) {
            job.log_limit = true;
            if (!job.exit_code) return reap(job);
        }
    }
    if (job.exit_code) return {};
    if (leader_exited(job)) return reap(job);
    return {};
}

void PosixJobs::prune_exited(JobId keep_id) {
    std::vector<std::pair<std::uint64_t, JobId>> exited;
    for (const auto& [id, job] : jobs_) {
        if (job.exit_code) exited.emplace_back(job.exit_order, id);
    }
    if (exited.size() <= options_.max_exited_jobs) return;
    std::ranges::sort(exited);
    std::size_t to_remove = exited.size() - options_.max_exited_jobs;
    for (const auto& [order, id] : exited) {
        (void)order;
        if (!to_remove) break;
        if (id == keep_id) continue;
        const auto found = jobs_.find(id);
        if (found != jobs_.end()) {
            ::unlink(found->second.path.c_str());
            jobs_.erase(found);
            --to_remove;
        }
    }
}

Result<std::unique_ptr<Jobs>> PosixJobs::create(const std::filesystem::path& directory, JobOptions options) {
    if (!options.max_running_jobs || !options.max_log_bytes || options.stop_grace.count() < 0)
        return failure("invalid", "job options must have positive running/log limits and non-negative stop grace");
    auto jobs = std::make_unique<PosixJobs>();
    jobs->options_ = options;
    jobs->directory_ =
        posix::FileDescriptor(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!jobs->directory_) return io_error("open job directory");
    std::error_code error;
    const auto temp = std::filesystem::temp_directory_path(error);
    if (error) return failure("io", "find temporary directory: " + error.message());
    sweep_abandoned(temp);
    auto pattern = (temp / (std::string(LOG_DIRECTORY_PREFIX) + "XXXXXX")).string();
    if (!::mkdtemp(pattern.data())) return io_error("create job log directory");
    jobs->logs_ = pattern;
    if (!write_record(jobs->logs_ / "owner", process_record(::getpid()))) {
        ::rmdir(jobs->logs_.c_str());
        return io_error("record job log directory owner");
    }
    return std::unique_ptr<Jobs>(std::move(jobs));
}

PosixJobs::~PosixJobs() {
    stop_all();
    if (!logs_.empty()) {
        ::unlink((logs_ / "owner").c_str());
        ::rmdir(logs_.c_str());
    }
}

void PosixJobs::stop_all() {
    const std::lock_guard lock(mutex_);
    bool running = false;
    for (auto& [id, job] : jobs_) {
        (void)id;
        if (job.exit_code) continue;
        ::kill(-job.pid, SIGTERM);
        running = true;
    }
    if (running && options_.stop_grace.count() > 0) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::min(options_.stop_grace, std::chrono::milliseconds(500));
        while (std::chrono::steady_clock::now() < deadline && std::ranges::any_of(jobs_, [](const auto& entry) {
                   return !entry.second.exit_code && !leader_exited(entry.second);
               }))
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (auto& [id, job] : jobs_) {
        (void)id;
        if (!job.exit_code) (void)reap(job);
        ::unlink(job.path.c_str());
    }
    jobs_.clear();
}

Result<JobId> PosixJobs::start(const JobSpec& spec) {
    const auto& arguments = spec.arguments;
    const auto has_nul = [](std::string_view text) { return text.find('\0') != std::string_view::npos; };
    if (arguments.empty() || arguments.front().empty()) return failure("invalid", "missing program");
    if (std::ranges::any_of(arguments, has_nul)) return failure("invalid", "arguments must not contain NUL");
    if (has_nul(spec.directory.native())) return failure("invalid", "directory must not contain NUL");
    for (const auto& [name, value] : spec.environment)
        if (name.empty() || name.find('=') != std::string::npos || has_nul(name) || has_nul(value))
            return failure("invalid", "environment names must be nonempty without '=' and values without NUL");
    // Built before fork: the child may only call async-signal-safe functions, so it just swaps environ.
    std::vector<std::string> environment;
    for (auto** entry = environ; *entry; ++entry) {
        const std::string_view text(*entry);
        const auto name = text.substr(0, text.find('='));
        if (std::ranges::none_of(spec.environment, [&](const auto& item) { return item.first == name; }))
            environment.emplace_back(text);
    }
    for (const auto& [name, value] : spec.environment) environment.push_back(name + '=' + value);
    std::vector<char*> envp;
    for (auto& entry : environment) envp.push_back(entry.data());
    envp.push_back(nullptr);
    const std::lock_guard lock(mutex_);
    std::size_t running = 0;
    for (auto& [id, job] : jobs_) {
        (void)id;
        if (auto result = refresh(job); !result) return std::unexpected(result.error());
        if (!job.exit_code) ++running;
    }
    prune_exited();
    if (running >= options_.max_running_jobs)
        return failure("invalid", "job limit reached (" + std::to_string(options_.max_running_jobs) + " running jobs)");
    const auto id = ++next_id_;
    const auto path = logs_ / (std::to_string(id) + ".log");
    posix::FileDescriptor log(::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600));
    if (!log) return io_error("create job log");
    int output_fds[2]{};
    if (::pipe(output_fds) < 0) {
        const auto saved = errno;
        ::unlink(path.c_str());
        errno = saved;
        return io_error("create job output pipe");
    }
    posix::FileDescriptor output_read(output_fds[0]);
    posix::FileDescriptor output_write(output_fds[1]);
    if (::fcntl(output_read.get(), F_SETFD, FD_CLOEXEC) < 0 || ::fcntl(output_write.get(), F_SETFD, FD_CLOEXEC) < 0) {
        const auto saved = errno;
        ::unlink(path.c_str());
        errno = saved;
        return io_error("configure job output pipe");
    }
    posix::FileDescriptor input;
    posix::FileDescriptor child_input;
    if (spec.interactive) {
        int sockets[2];
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) < 0) {
            const auto saved = errno;
            ::unlink(path.c_str());
            errno = saved;
            return io_error("create job input");
        }
        input = posix::FileDescriptor(sockets[0]);
        child_input = posix::FileDescriptor(sockets[1]);
        if (::fcntl(input.get(), F_SETFD, FD_CLOEXEC) < 0 || ::fcntl(child_input.get(), F_SETFD, FD_CLOEXEC) < 0) {
            const auto saved = errno;
            ::unlink(path.c_str());
            errno = saved;
            return io_error("configure job input");
        }
    } else {
        child_input = posix::FileDescriptor(::open("/dev/null", O_RDONLY | O_CLOEXEC));
        if (!child_input) {
            const auto saved = errno;
            ::unlink(path.c_str());
            errno = saved;
            return io_error("open /dev/null");
        }
    }
    std::vector<char*> argv;
    for (const auto& argument : arguments) argv.push_back(const_cast<char*>(argument.c_str()));
    argv.push_back(nullptr);
    const auto pid = ::fork();
    if (pid < 0) {
        const auto saved = errno;
        ::unlink(path.c_str());
        errno = saved;
        return io_error("start command");
    }
    if (pid == 0) {
        posix::reset_child_signals();
        if (::setpgid(0, 0) < 0 || ::fchdir(directory_.get()) < 0 ||
            (!spec.directory.empty() && ::chdir(spec.directory.c_str()) < 0) ||
            ::dup2(child_input.get(), STDIN_FILENO) < 0 || ::dup2(output_write.get(), STDOUT_FILENO) < 0 ||
            ::dup2(output_write.get(), STDERR_FILENO) < 0)
            ::_exit(126);
        environ = envp.data();
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    register_child_group(pid);
    output_write.reset();
    Job job;
    job.pid = pid;
    job.arguments = arguments;
    job.log = std::move(log);
    job.input = std::move(input);
    job.path = path;
    job.capture = std::make_shared<OutputCaptureState>();
    auto& started = jobs_.emplace(id, std::move(job)).first->second;
    try {
        started.output =
            std::jthread([output = std::move(output_read), log_fd = started.log.get(), pid,
                          max_bytes = options_.max_log_bytes, capture = started.capture](std::stop_token stop) mutable {
                capture_output(stop, std::move(output), log_fd, pid, max_bytes, capture);
            });
    } catch (const std::system_error& error) {
        ::kill(-pid, SIGKILL);
        unregister_child_group(pid);
        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
        ::unlink(path.c_str());
        jobs_.erase(id);
        return failure("io", "start job output reader: " + std::string(error.what()));
    }
    (void)write_record(record_path(started), process_record(pid));
    return id;
}

Result<JobOutput> PosixJobs::read_output(JobId id, ReadOptions options, std::stop_token stop_token) {
    const auto [offset, max_bytes, wait] = options;
    if (!max_bytes || max_bytes > 65536 || wait.count() < 0 || wait > std::chrono::seconds(300))
        return failure("invalid", "invalid job output limit or wait");
    const auto deadline = std::chrono::steady_clock::now() + wait;
    for (;;) {
        if (stop_token.stop_requested()) return failure("cancelled", "cancelled");
        {
            const std::lock_guard lock(mutex_);
            auto found = jobs_.find(id);
            if (found == jobs_.end()) return failure("invalid", "unknown job");
            auto& job = found->second;
            if (auto result = refresh(job); !result) return std::unexpected(result.error());
            auto size = log_size(job);
            if (!size) return std::unexpected(size.error());
            if (offset > *size) return failure("invalid", "job output offset is past the end");
            if (offset < *size || job.exit_code || std::chrono::steady_clock::now() >= deadline) {
                std::string text(std::min<std::uint64_t>(max_bytes, *size - offset), '\0');
                if (!text.empty()) {
                    ssize_t count;
                    do {
                        count = ::pread(job.log.get(), text.data(), text.size(), static_cast<off_t>(offset));
                    } while (count < 0 && errno == EINTR);
                    if (count < 0) return io_error("read job log");
                    text.resize(static_cast<std::size_t>(count));
                }
                const auto next_offset = offset + text.size();
                JobOutput result{
                    {id, job.arguments, job.exit_code, *size, job.path, job.log_limit}, std::move(text), next_offset};
                prune_exited(id);
                return result;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

Result<void> PosixJobs::write_input(JobId id, std::string_view text) {
    const std::lock_guard lock(mutex_);
    auto found = jobs_.find(id);
    if (found == jobs_.end()) return failure("invalid", "unknown job");
    auto& job = found->second;
    if (auto result = refresh(job); !result) return result;
    if (!job.input) return failure("invalid", "job is not running with interactive input");
    if (text.size() > 4096) return failure("invalid", "job input exceeds 4096 bytes");
    const auto size = text.size();
    while (!text.empty()) {
        const auto count = ::send(job.input.get(), text.data(), text.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return io_error("write job input after " + std::to_string(size - text.size()) + " bytes");
        text.remove_prefix(static_cast<std::size_t>(count));
    }
    return {};
}

Result<void> PosixJobs::stop(JobId id) {
    const std::lock_guard lock(mutex_);
    auto found = jobs_.find(id);
    if (found == jobs_.end()) return failure("invalid", "unknown job");
    auto& job = found->second;
    if (auto result = refresh(job); !result) return result;
    if (job.exit_code) return failure("closed", "job has already exited");
    // Give servers a brief SIGTERM grace period to release ports and lock files before SIGKILL.
    if (options_.stop_grace.count() > 0) {
        if (::kill(-job.pid, SIGTERM) < 0 && errno != ESRCH && errno != EPERM) return io_error("stop job");
        const auto deadline = std::chrono::steady_clock::now() + options_.stop_grace;
        while (!leader_exited(job) && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    auto reaped = reap(job);
    if (reaped) prune_exited(id);
    return reaped;
}

Result<std::vector<JobStatus>> PosixJobs::list() {
    const std::lock_guard lock(mutex_);
    for (auto& [id, job] : jobs_) {
        (void)id;
        if (auto refreshed = refresh(job); !refreshed) return std::unexpected(refreshed.error());
    }
    prune_exited();
    std::vector<JobStatus> result;
    for (const auto& [id, job] : jobs_) {
        auto entry = status(id, job);
        if (!entry) return std::unexpected(entry.error());
        result.push_back(std::move(*entry));
    }
    return result;
}

} // namespace

Result<std::unique_ptr<Jobs>> Jobs::open(const std::filesystem::path& directory, JobOptions options) {
    return PosixJobs::create(directory, options);
}

} // namespace liteapp::process

#else

namespace liteapp::process {

Result<std::unique_ptr<Jobs>> Jobs::open(const std::filesystem::path&, JobOptions) { return std::make_unique<Jobs>(); }

} // namespace liteapp::process

#endif
