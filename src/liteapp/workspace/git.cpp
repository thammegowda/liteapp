#include "liteapp/workspace/git.h"

#include <array>
#include <utility>

namespace liteapp::workspace {
namespace {

bool valid_utf8(std::string_view text) {
    for (std::size_t index = 0; index < text.size();) {
        const auto lead = static_cast<unsigned char>(text[index]);
        if (lead == 0) return false;
        if (lead < 0x80) {
            ++index;
            continue;
        }
        std::size_t length = 0;
        std::uint32_t point = 0;
        if ((lead & 0xE0U) == 0xC0U) {
            length = 2;
            point = lead & 0x1FU;
        } else if ((lead & 0xF0U) == 0xE0U) {
            length = 3;
            point = lead & 0x0FU;
        } else if ((lead & 0xF8U) == 0xF0U) {
            length = 4;
            point = lead & 0x07U;
        } else {
            return false;
        }
        if (index + length > text.size()) return false;
        for (std::size_t offset = 1; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xC0U) != 0x80U) return false;
            point = (point << 6U) | (next & 0x3FU);
        }
        constexpr std::array<std::uint32_t, 5> minimum{0, 0, 0x80, 0x800, 0x10000};
        if (point < minimum[length] || point > 0x10FFFF || (point >= 0xD800 && point <= 0xDFFF)) return false;
        index += length;
    }
    return true;
}

}  // namespace

Git::Git(Workspace workspace, std::string prefix) : workspace_(std::move(workspace)), prefix_(std::move(prefix)) {}

std::optional<Git> Git::find(const Workspace& workspace) {
    auto prefix = workspace.execute({"git", "rev-parse", "--show-prefix"});
    if (!prefix || prefix->exit_code != 0) return std::nullopt;
    auto value = std::move(prefix->output);
    while (!value.empty() && (value.back() == '\n' || value.back() == '\r')) value.pop_back();
    return Git(workspace, std::move(value));
}

std::vector<GitChange> Git::status() const {
    std::vector<GitChange> result;
    auto status = workspace_.execute(
        {"git", "-c", "core.quotepath=off", "status", "--porcelain=v1", "-z", "--untracked-files=all", "--", "."});
    if (!status || status->exit_code != 0) return result;
    const auto& output = status->output;
    for (std::size_t start = 0; start + 3 < output.size();) {
        const auto end = output.find('\0', start);
        if (end == std::string::npos) break;
        const auto code = output.substr(start, 2);
        auto path = output.substr(start + 3, end - start - 3);
        start = end + 1;
        if (code[0] == 'R' || code[0] == 'C') {
            const auto original = output.find('\0', start);  // renames list the original path next
            start = original == std::string::npos ? output.size() : original + 1;
        }
        if (!path.starts_with(prefix_)) continue;
        path.erase(0, prefix_.size());
        const char* kind = code == "??"                             ? "untracked"
                           : code.find('D') != std::string::npos   ? "deleted"
                           : code.find('A') != std::string::npos   ? "added"
                           : code[0] == 'R'                        ? "renamed"
                                                                   : "modified";
        result.push_back({std::move(path), kind});
    }
    return result;
}

std::optional<std::string> Git::head_text(std::string_view path) const {
    auto text = head_text_checked(path);
    return text ? *text : std::nullopt;
}

Result<std::optional<std::string>> Git::head_text_checked(std::string_view path) const {
    auto normalized = workspace_.normalize(path, false);
    if (!normalized) return std::unexpected(normalized.error());
    auto old = workspace_.execute({"git", "show", "HEAD:./" + *normalized});
    if (!old) return std::unexpected(old.error());
    if (old->timed_out) return std::unexpected(Error{"timeout", "reading the committed file timed out"});
    if (old->truncated) return std::unexpected(Error{"too_large", "committed file exceeds the command output limit"});
    if (old->exit_code != 0) {
        if (old->output.find("does not exist in 'HEAD'") != std::string::npos ||
            old->output.find("exists on disk, but not in 'HEAD'") != std::string::npos)
            return std::nullopt;
        return std::unexpected(Error{"git", "cannot read committed file: " + old->output});
    }
    if (!valid_utf8(old->output)) return std::unexpected(Error{"binary", "binary file"});
    return std::move(old->output);
}

}  // namespace liteapp::workspace
