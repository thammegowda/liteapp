#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>

#include <gtest/gtest.h>

#include "liteapp/process/child_groups.h"
#include "liteapp/process/jobs.h"
#include "support.h"

#if defined(__unix__) || defined(__APPLE__)

#include "liteapp/core/posix.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>

namespace {

using liteapp::process::Jobs;
using liteapp::testing::TemporaryDirectory;

} // namespace

TEST(FrameworkProcess, DefaultImplementationReportsUnsupported) {
    Jobs jobs;
    const auto unsupported = [](const auto& result) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error().code, "unsupported");
    };
    unsupported(jobs.start({.arguments = {"/bin/sh"}}));
    unsupported(jobs.read_output(1));
    unsupported(jobs.write_input(1, "hello"));
    unsupported(jobs.stop(1));
    unsupported(jobs.list());
    jobs.stop_all();
}

TEST(FrameworkProcess, InteractiveInputAndClosedStdin) {
    TemporaryDirectory directory;
    auto opened = Jobs::open(directory.path);
    ASSERT_TRUE(opened);
    auto& jobs = *opened;
    auto id = jobs->start(
        {.arguments = {"/bin/sh", "-c", "read answer; printf 'answer=%s' \"$answer\""}, .interactive = true});
    ASSERT_TRUE(id) << id.error().message;
    ASSERT_TRUE(jobs->write_input(*id, "yes\n"));
    auto output = jobs->read_output(*id, {.wait = std::chrono::milliseconds(1000)});
    ASSERT_TRUE(output) << output.error().message;
    EXPECT_EQ(output->text, "answer=yes");

    auto closed_id =
        jobs->start({.arguments = {"/bin/sh", "-c", "exec 0<&-; printf ready; sleep 30"}, .interactive = true});
    ASSERT_TRUE(closed_id) << closed_id.error().message;
    auto ready = jobs->read_output(*closed_id, {.wait = std::chrono::milliseconds(1000)});
    ASSERT_TRUE(ready) << ready.error().message;
    ASSERT_EQ(ready->text, "ready");
    EXPECT_FALSE(jobs->write_input(*closed_id, "hello"));
    ASSERT_TRUE(jobs->stop(*closed_id));
}

TEST(FrameworkProcess, RunsInTheRequestedDirectoryWithExtraEnvironment) {
    TemporaryDirectory directory;
    std::filesystem::create_directory(directory.path / "sub");
    auto jobs = Jobs::open(directory.path);
    ASSERT_TRUE(jobs);
    auto id = (*jobs)->start({.arguments = {"/bin/sh", "-c", "basename \"$PWD\"; echo \"$LITEAPP_TEST\" \"$HOME\""},
                              .directory = "sub",
                              .environment = {{"LITEAPP_TEST", "hello"}, {"HOME", "/elsewhere"}}});
    ASSERT_TRUE(id);
    std::string text;
    std::optional<int> exit_code;
    for (int attempt = 0; attempt < 100 && !exit_code; ++attempt) {
        auto page = (*jobs)->read_output(*id, {.offset = text.size(), .wait = std::chrono::milliseconds{100}});
        ASSERT_TRUE(page);
        text += page->text;
        if (page->next_offset == page->job.log_bytes) exit_code = page->job.exit_code;
    }
    EXPECT_EQ(exit_code, 0);
    EXPECT_EQ(text, "sub\nhello /elsewhere\n");
    EXPECT_FALSE((*jobs)->start({.arguments = {"/bin/true"}, .environment = {{"A=B", "c"}}}));
}

TEST(FrameworkProcess, KillChildGroupsStopsRunningJobs) {
    TemporaryDirectory directory;
    auto jobs = Jobs::open(directory.path);
    ASSERT_TRUE(jobs);
    auto id = (*jobs)->start({.arguments = {"/bin/sh", "-c", "sleep 300"}});
    ASSERT_TRUE(id);
    liteapp::process::kill_child_groups();
    std::optional<int> exit_code;
    for (int attempt = 0; attempt < 100 && !exit_code; ++attempt) {
        auto listed = (*jobs)->list();
        ASSERT_TRUE(listed);
        exit_code = listed->front().exit_code;
        if (!exit_code) std::this_thread::sleep_for(std::chrono::milliseconds{20});
    }
    EXPECT_EQ(exit_code, 128 + SIGKILL);
}

TEST(FrameworkProcess, ChildSignalResetRestoresTerminationDefaults) {
    const auto child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        struct sigaction ignored{};
        ignored.sa_handler = SIG_IGN;
        sigemptyset(&ignored.sa_mask);
        ::sigaction(SIGINT, &ignored, nullptr);
        ::sigaction(SIGTERM, &ignored, nullptr);
        liteapp::posix::reset_child_signals();
        struct sigaction interrupt{}, terminate{};
        ::sigaction(SIGINT, nullptr, &interrupt);
        ::sigaction(SIGTERM, nullptr, &terminate);
        ::_exit(interrupt.sa_handler == SIG_DFL && terminate.sa_handler == SIG_DFL ? 0 : 1);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    ASSERT_TRUE(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

// A process killed without running destructors leaves its jobs running; the next Jobs::open stops them.
TEST(FrameworkProcess, OpenStopsJobsOfAnAbandonedOwner) {
    TemporaryDirectory directory;
    const auto pid_file = directory.path / "job.pid";
    const auto logs_file = directory.path / "logs";
    const auto owner = ::fork();
    ASSERT_GE(owner, 0);
    if (owner == 0) {
        auto jobs = Jobs::open(directory.path);
        if (!jobs) ::_exit(1);
        auto id =
            (*jobs)->start({.arguments = {"/bin/sh", "-c", "echo $$ > \"$0\"; exec sleep 300", pid_file.string()}});
        auto listed = (*jobs)->list();
        if (!id || !listed) ::_exit(1);
        std::ofstream(logs_file) << listed->front().log_path.parent_path().string();
        std::error_code error;
        for (int attempt = 0; attempt < 200; ++attempt) {
            const auto size = std::filesystem::file_size(pid_file, error);
            if (!error && size > 0) break;
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
        ::_exit(0);
    }
    int status = 0;
    ASSERT_EQ(::waitpid(owner, &status, 0), owner);
    ASSERT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    pid_t job = 0;
    std::ifstream(pid_file) >> job;
    std::string logs;
    std::getline(std::ifstream(logs_file), logs);
    ASSERT_GT(job, 1);
    ASSERT_EQ(::kill(job, 0), 0) << "the orphaned job must still be running before the sweep";

    auto jobs = Jobs::open(directory.path);
    ASSERT_TRUE(jobs);
    bool gone = false;
    for (int attempt = 0; attempt < 200 && !gone; ++attempt) {
        gone = ::kill(job, 0) < 0 && errno == ESRCH;
        if (!gone) std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    if (!gone) ::kill(job, SIGKILL);
    EXPECT_TRUE(gone);
    EXPECT_FALSE(std::filesystem::exists(logs));
}

TEST(FrameworkProcess, EnforcesLogLimitWithoutPollingOutput) {
    TemporaryDirectory directory;
    liteapp::process::JobOptions options;
    options.max_log_bytes = 1024;
    options.stop_grace = std::chrono::milliseconds{0};
    auto opened = Jobs::open(directory.path, options);
    ASSERT_TRUE(opened) << opened.error().message;
    auto& jobs = **opened;
    auto started = jobs.start({.arguments = {"/bin/sh", "-c", "while :; do printf 1234567890; done"}});
    ASSERT_TRUE(started) << started.error().message;

    std::optional<liteapp::process::JobStatus> stopped;
    for (int attempt = 0; attempt < 200; ++attempt) {
        auto current = jobs.list();
        ASSERT_TRUE(current) << current.error().message;
        ASSERT_EQ(current->size(), 1U);
        if (current->front().log_limit) {
            stopped = current->front();
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    ASSERT_TRUE(stopped) << "a job must be capped even if no caller reads its output";
    EXPECT_FALSE(stopped->running());
    EXPECT_LE(stopped->log_bytes, options.max_log_bytes);

    // Subsequent refreshes and starts must not re-reap the already-exited log-limited job.
    auto follow_up = jobs.start({.arguments = {"/bin/sh", "-c", "printf ok"}});
    ASSERT_TRUE(follow_up) << follow_up.error().message;
    auto listed = jobs.list();
    ASSERT_TRUE(listed) << listed.error().message;
}

#endif
