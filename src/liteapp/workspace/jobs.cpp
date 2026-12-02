#include "liteapp/workspace/jobs.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

#if defined(__unix__) || defined(__APPLE__)
#include "liteapp/core/posix.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace liteapp::workspace {
namespace {

std::unexpected<Error> unsupported() { return std::unexpected(Error{"unsupported", "jobs require POSIX"}); }

} // namespace

Result<std::int64_t> Jobs::start(const std::vector<std::string>&, bool) { return unsupported(); }
Result<JobOutput> Jobs::output(std::int64_t, std::uint64_t, std::size_t, std::chrono::milliseconds, std::stop_token) {
    return unsupported();
}
Result<void> Jobs::input(std::int64_t, std::string_view) { return unsupported(); }
Result<void> Jobs::stop(std::int64_t) { return unsupported(); }
Result<std::vector<JobOutput>> Jobs::list() { return unsupported(); }
void Jobs::close_all() {}

} // namespace liteapp::workspace

#if defined(__unix__) || defined(__APPLE__)

namespace liteapp::workspace {
namespace {

std::unexpected<Error> failure(std::string code, std::string message) {
    return std::unexpected(Error{std::move(code), std::move(message)});
}

std::unexpected<Error> io_error(std::string operation) {
    return failure("io", std::move(operation) + ": " + std::strerror(errno));
}

class PosixJobs final : public Jobs {
public:
    static Result<std::unique_ptr<Jobs>> create(const std::filesystem::path& directory);
    ~PosixJobs() override;

    Result<std::int64_t> start(const std::vector<std::string>& arguments, bool interactive) override;
    Result<JobOutput> output(std::int64_t id, std::uint64_t offset, std::size_t max_bytes,
                             std::chrono::milliseconds wait, std::stop_token stop) override;
    Result<void> input(std::int64_t id, std::string_view text) override;
    Result<void> stop(std::int64_t id) override;
    Result<std::vector<JobOutput>> list() override;
    void close_all() override;

private:
    struct Job {
        pid_t pid;
        std::vector<std::string> arguments;
        posix::FileDescriptor log;
        posix::FileDescriptor input;
        std::filesystem::path path;
        std::optional<int> exit_code;
    };

    Result<void> refresh(Job& job);

    posix::FileDescriptor directory_;
    std::filesystem::path logs_;
    std::map<std::int64_t, Job> jobs_;
    std::int64_t next_id_{0};
    std::mutex mutex_;
};

Result<void> PosixJobs::refresh(Job& job) {
    if (job.exit_code) return {};
    siginfo_t info{};
    if (::waitid(P_PID, static_cast<id_t>(job.pid), &info, WEXITED | WNOHANG | WNOWAIT) < 0)
        return io_error("inspect command");
    if (!info.si_pid) return {};
    // The unreaped leader reserves the process-group ID until descendants have been stopped.
    // macOS may report EPERM when the only remaining group member is the exited leader.
    if (::kill(-job.pid, SIGKILL) < 0 && errno != ESRCH && errno != EPERM) return io_error("stop command descendants");
    int status = 0;
    while (::waitpid(job.pid, &status, 0) < 0) {
        if (errno != EINTR) return io_error("reap command");
    }
    job.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    job.input.reset();
    return {};
}

Result<std::unique_ptr<Jobs>> PosixJobs::create(const std::filesystem::path& directory) {
    auto jobs = std::make_unique<PosixJobs>();
    jobs->directory_ =
        posix::FileDescriptor(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!jobs->directory_) return io_error("open job directory");
    std::error_code error;
    const auto temp = std::filesystem::temp_directory_path(error);
    if (error) return failure("io", "find temporary directory: " + error.message());
    auto pattern = (temp / "liteapp-jobs-XXXXXX").string();
    if (!::mkdtemp(pattern.data())) return io_error("create job log directory");
    jobs->logs_ = pattern;
    return std::unique_ptr<Jobs>(std::move(jobs));
}

PosixJobs::~PosixJobs() {
    close_all();
    if (!logs_.empty()) ::rmdir(logs_.c_str());
}

void PosixJobs::close_all() {
    const std::lock_guard lock(mutex_);
    for (auto& [id, job] : jobs_) {
        (void)id;
        if (!job.exit_code) {
            ::kill(-job.pid, SIGKILL);
            ::kill(job.pid, SIGKILL);
            while (::waitpid(job.pid, nullptr, 0) < 0 && errno == EINTR) {
            }
        }
        ::unlink(job.path.c_str());
    }
    jobs_.clear();
}

Result<std::int64_t> PosixJobs::start(const std::vector<std::string>& arguments, bool interactive) {
    if (arguments.empty() || arguments.front().empty()) return failure("invalid", "missing program");
    for (const auto& argument : arguments)
        if (argument.find('\0') != std::string::npos) return failure("invalid", "arguments must not contain NUL");
    const std::lock_guard lock(mutex_);
    std::size_t running = 0;
    for (auto& [id, job] : jobs_) {
        (void)id;
        if (auto result = refresh(job); !result) return std::unexpected(result.error());
        if (!job.exit_code) ++running;
    }
    if (running >= 64) return failure("invalid", "job limit reached (64 running jobs)");
    const auto id = ++next_id_;
    const auto path = logs_ / (std::to_string(id) + ".log");
    posix::FileDescriptor log(::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600));
    if (!log) return io_error("create job log");
    posix::FileDescriptor input;
    posix::FileDescriptor child_input;
    if (interactive) {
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
        if (::setpgid(0, 0) < 0 || ::fchdir(directory_.get()) < 0 || ::dup2(child_input.get(), STDIN_FILENO) < 0 ||
            ::dup2(log.get(), STDOUT_FILENO) < 0 || ::dup2(log.get(), STDERR_FILENO) < 0)
            ::_exit(126);
        ::execvp(argv[0], argv.data());
        ::_exit(127);
    }
    ::setpgid(pid, pid);
    jobs_.emplace(id, Job{pid, arguments, std::move(log), std::move(input), path, std::nullopt});
    return id;
}

Result<JobOutput> PosixJobs::output(std::int64_t id, std::uint64_t offset, std::size_t max_bytes,
                                    std::chrono::milliseconds wait, std::stop_token stop_token) {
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
            struct stat info{};
            if (::fstat(job.log.get(), &info) < 0) return io_error("stat job log");
            const auto size = static_cast<std::uint64_t>(info.st_size);
            if (offset > size) return failure("invalid", "job output offset is past the end");
            if (offset < size || job.exit_code || std::chrono::steady_clock::now() >= deadline) {
                std::string text(std::min<std::uint64_t>(max_bytes, size - offset), '\0');
                if (!text.empty()) {
                    ssize_t count;
                    do {
                        count = ::pread(job.log.get(), text.data(), text.size(), static_cast<off_t>(offset));
                    } while (count < 0 && errno == EINTR);
                    if (count < 0) return io_error("read job log");
                    text.resize(static_cast<std::size_t>(count));
                }
                const auto next_offset = offset + text.size();
                return JobOutput{id, job.arguments, std::move(text), next_offset, size, job.path, job.exit_code};
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
}

Result<void> PosixJobs::input(std::int64_t id, std::string_view text) {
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

Result<void> PosixJobs::stop(std::int64_t id) {
    const std::lock_guard lock(mutex_);
    auto found = jobs_.find(id);
    if (found == jobs_.end()) return failure("invalid", "unknown job");
    auto& job = found->second;
    if (auto result = refresh(job); !result) return result;
    if (job.exit_code) return failure("closed", "job has already exited");
    if (::kill(-job.pid, SIGKILL) < 0 && errno != ESRCH) return io_error("stop job");
    if (::kill(job.pid, SIGKILL) < 0 && errno != ESRCH) return io_error("stop job leader");
    int status = 0;
    while (::waitpid(job.pid, &status, 0) < 0) {
        if (errno != EINTR) return io_error("reap job");
    }
    job.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    job.input.reset();
    return {};
}

Result<std::vector<JobOutput>> PosixJobs::list() {
    const std::lock_guard lock(mutex_);
    std::vector<JobOutput> result;
    for (auto& [id, job] : jobs_) {
        if (auto refreshed = refresh(job); !refreshed) return std::unexpected(refreshed.error());
        struct stat info{};
        if (::fstat(job.log.get(), &info) < 0) return io_error("stat job log");
        result.push_back({id, job.arguments, {}, 0, static_cast<std::uint64_t>(info.st_size), job.path, job.exit_code});
    }
    return result;
}

} // namespace

Result<std::unique_ptr<Jobs>> Jobs::open(const std::filesystem::path& directory) {
    return PosixJobs::create(directory);
}

} // namespace liteapp::workspace

#else

namespace liteapp::workspace {

Result<std::unique_ptr<Jobs>> Jobs::open(const std::filesystem::path&) { return std::make_unique<Jobs>(); }

} // namespace liteapp::workspace

#endif
