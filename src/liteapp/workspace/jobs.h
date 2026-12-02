#pragma once

#include "liteapp/core/result.h"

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

struct JobOutput {
    std::int64_t id;
    std::vector<std::string> arguments;
    std::string output;
    std::uint64_t next_offset;
    std::uint64_t total_bytes;
    std::filesystem::path log_path;
    std::optional<int> exit_code;
};

// Owns commands and their private logs for its lifetime. open() selects the native implementation.
// The default implementation reports "unsupported"; the POSIX implementation stops and reaps jobs on destruction.
class Jobs {
public:
    Jobs() = default;
    static Result<std::unique_ptr<Jobs>> open(const std::filesystem::path& directory);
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
};

} // namespace liteapp::workspace
