// SPDX-License-Identifier: MIT
#include "directorytreeutil.hpp"

#include "directorytree.hpp"
#include "filesystemutil.hpp"

#include <exec/task.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace makebelieve {

namespace {

// An opened file over bytes of its own, as DirectoryTreeUtil::memory_file
// describes.
class MemoryFile final : public OpenedFile {
  std::shared_ptr<const std::string> m_bytes;
  std::chrono::file_clock::time_point m_mtime;

 public:
  MemoryFile(std::shared_ptr<const std::string> bytes,
             std::chrono::file_clock::time_point mtime)
      : m_bytes(std::move(bytes)), m_mtime(mtime) {}

  [[nodiscard]] std::expected<FileInfo, std::error_code> stat() const override {
    return FileInfo{.size = m_bytes->size(), .mtime = m_mtime};
  }

  [[nodiscard]] ReadSender read(Offset offset,
                                std::size_t size) const override {
    return stdexec::just() |
           stdexec::then(
               [this, offset,
                size]() -> std::expected<std::string, std::error_code> {
                 if (offset < 0) {
                   return std::unexpected(
                       std::make_error_code(std::errc::invalid_argument));
                 }
                 if (static_cast<std::uint64_t>(offset) >= m_bytes->size()) {
                   return std::string{};
                 }
                 return m_bytes->substr(static_cast<std::size_t>(offset), size);
               });
  }
};

std::string describe(const std::filesystem::path& path) {
  return path.empty() ? std::string("<root>")
                      : FileSystemUtil::path_to_utf8(path);
}

std::string kind_name(const EntryInfo& info) {
  return std::holds_alternative<FileInfo>(info) ? "a file" : "a directory";
}

std::string join(const std::vector<std::string>& values) {
  std::string result;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      result += ", ";
    }
    result += values[i];
  }
  return result;
}

std::vector<std::string> sorted_names(const std::vector<TreeEntry>& entries) {
  std::vector<std::string> names;
  names.reserve(entries.size());
  for (const TreeEntry& entry : entries) {
    names.push_back(FileSystemUtil::path_to_utf8(entry.name));
  }
  std::ranges::sort(names);
  return names;
}

// Recurses one level per directory nesting, so depth is bounded by the
// tree's own depth rather than anything attacker- or caller-controlled.
// NOLINTNEXTLINE(misc-no-recursion)
std::string diff_at(const DirectoryTree& a,
                    const DirectoryTree& b,
                    const std::filesystem::path& path) {
  const std::expected<EntryInfo, std::error_code> status_a =
      DirectoryTreeUtil::status(a, path);
  const std::expected<EntryInfo, std::error_code> status_b =
      DirectoryTreeUtil::status(b, path);

  if (status_a.has_value() != status_b.has_value()) {
    return std::format("{}: exists in {} but not the other", describe(path),
                       status_a.has_value() ? "a" : "b");
  }
  if (!status_a.has_value()) {
    return {};  // Missing from both - nothing further to compare here.
  }

  if (status_a->index() != status_b->index()) {
    return std::format("{}: is {} in a and {} in b", describe(path),
                       kind_name(*status_a), kind_name(*status_b));
  }

  if (std::holds_alternative<FileInfo>(*status_a)) {
    const std::expected<std::string, std::error_code> content_a =
        DirectoryTreeUtil::wait_read(DirectoryTreeUtil::read_whole(a, path));
    const std::expected<std::string, std::error_code> content_b =
        DirectoryTreeUtil::wait_read(DirectoryTreeUtil::read_whole(b, path));
    if (!content_a.has_value() || !content_b.has_value()) {
      return std::format("{}: failed to read from {}", describe(path),
                         !content_a.has_value() ? "a" : "b");
    }
    if (*content_a != *content_b) {
      return std::format("{}: content differs ({} bytes in a, {} bytes in b)",
                         describe(path), content_a->size(), content_b->size());
    }
    return {};
  }

  const std::expected<std::vector<TreeEntry>, std::error_code> ls_a =
      DirectoryTreeUtil::ls(a, path);
  const std::expected<std::vector<TreeEntry>, std::error_code> ls_b =
      DirectoryTreeUtil::ls(b, path);
  if (!ls_a.has_value() || !ls_b.has_value()) {
    return std::format("{}: failed to list {}", describe(path),
                       !ls_a.has_value() ? "a" : "b");
  }

  const std::vector<std::string> names_a = sorted_names(*ls_a);
  const std::vector<std::string> names_b = sorted_names(*ls_b);
  if (names_a != names_b) {
    return std::format("{}: children differ (a has [{}], b has [{}])",
                       describe(path), join(names_a), join(names_b));
  }

  for (const std::string& name : names_a) {
    std::string child_diff =
        diff_at(a, b, path / FileSystemUtil::path_from_utf8(name));
    if (!child_diff.empty()) {
      return child_diff;
    }
  }
  return {};
}

exec::task<std::expected<std::string, std::error_code>> read_file_range(
    const DirectoryTree& tree,
    std::filesystem::path path,
    Offset offset,
    std::size_t size) {
  // Keep the path-read convention for empty requests and invalid offsets,
  // including rejection of an escaping path before examining the range.
  if (size == 0 || offset < 0) {
    const std::filesystem::path normal = path.lexically_normal();
    if (path.has_root_path() ||
        (normal.begin() != normal.end() && *normal.begin() == "..")) {
      co_return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }
    if (offset < 0) {
      co_return std::unexpected(
          std::make_error_code(std::errc::invalid_argument));
    }
    co_return std::string{};
  }
  std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened =
      co_await tree.open(path);
  if (!opened) {
    co_return std::unexpected(opened.error());
  }
  co_return co_await (*opened)->read(offset, size);
}

exec::task<std::expected<std::string, std::error_code>> read_whole_file(
    const DirectoryTree& tree,
    std::filesystem::path path,
    OpenContext context) {
  std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened =
      co_await tree.open(path, context);
  if (!opened) {
    co_return std::unexpected(opened.error());
  }
  constexpr std::size_t chunk_size = std::size_t{64} * 1024;
  std::string content;
  for (;;) {
    std::expected<std::string, std::error_code> chunk =
        co_await (*opened)->read(static_cast<Offset>(content.size()),
                                 chunk_size);
    if (!chunk) {
      co_return std::unexpected(chunk.error());
    }
    content += *chunk;
    if (chunk->size() < chunk_size) {
      co_return content;
    }
  }
}

}  // namespace

std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
DirectoryTreeUtil::open(const DirectoryTree& tree,
                        const std::filesystem::path& path,
                        const OpenContext& context) {
  auto result = stdexec::sync_wait(stdexec::write_env(
      tree.open(path, context),
      stdexec::prop{stdexec::get_stop_token, stdexec::inplace_stop_token{}}));
  if (!result) {
    return std::unexpected(std::make_error_code(std::errc::operation_canceled));
  }
  return std::move(std::get<0>(*result));
}

namespace {

// Blocks for @a sender, mapping stopped to `operation_canceled`.
template <std::move_constructible T>
std::expected<T, std::error_code> wait_for(FileSender<T> sender) {
  auto result = stdexec::sync_wait(stdexec::write_env(
      std::move(sender),
      stdexec::prop{stdexec::get_stop_token, stdexec::inplace_stop_token{}}));
  if (!result) {
    return std::unexpected(std::make_error_code(std::errc::operation_canceled));
  }
  return std::move(std::get<0>(*result));
}

}  // namespace

std::expected<EntryInfo, std::error_code> DirectoryTreeUtil::status(
    const DirectoryTree& tree,
    const std::filesystem::path& path,
    const OpenContext& context) {
  return wait_for(tree.status(path, context));
}

std::expected<std::vector<TreeEntry>, std::error_code> DirectoryTreeUtil::ls(
    const DirectoryTree& tree,
    const std::filesystem::path& path,
    const OpenContext& context) {
  return wait_for(tree.ls(path, context));
}

std::expected<std::string, std::error_code> DirectoryTreeUtil::read(
    const DirectoryTree& tree,
    const std::filesystem::path& path,
    Offset offset,
    std::size_t size) {
  return wait_read(read_range(tree, path, offset, size));
}

ReadSender DirectoryTreeUtil::read_range(const DirectoryTree& tree,
                                         const std::filesystem::path& path,
                                         Offset offset,
                                         std::size_t size) {
  return stdexec::write_env(
      read_file_range(tree, path, offset, size),
      stdexec::prop{stdexec::get_start_scheduler, stdexec::inline_scheduler{}});
}

ReadSender DirectoryTreeUtil::read_whole(const DirectoryTree& tree,
                                         const std::filesystem::path& path,
                                         const OpenContext& context) {
  return stdexec::write_env(
      read_whole_file(tree, path, context),
      stdexec::prop{stdexec::get_start_scheduler, stdexec::inline_scheduler{}});
}

std::expected<std::string, std::error_code> DirectoryTreeUtil::wait_read(
    ReadSender sender) {
  auto result = stdexec::sync_wait(stdexec::write_env(
      std::move(sender),
      stdexec::prop{stdexec::get_stop_token, stdexec::inplace_stop_token{}}));
  if (!result) {
    return std::unexpected(std::make_error_code(std::errc::operation_canceled));
  }
  return std::move(std::get<0>(*result));
}

std::string DirectoryTreeUtil::diff(const DirectoryTree& a,
                                    const DirectoryTree& b) {
  return diff_at(a, b, std::filesystem::path{});
}

bool DirectoryTreeUtil::equal(const DirectoryTree& a, const DirectoryTree& b) {
  return diff(a, b).empty();
}

std::error_code DirectoryTreeUtil::write_file(const std::filesystem::path& path,
                                              const OpenedFile& file) {
  // Big enough that a large file takes few reads, small enough that a piece
  // never holds much of one in memory.
  constexpr std::size_t k_piece_bytes = std::size_t{1} << 20;
  Offset offset = 0;
  return FileSystemUtil::write_file(
      path, [&]() -> std::expected<std::string, std::error_code> {
        std::expected<std::string, std::error_code> piece =
            wait_read(file.read(offset, k_piece_bytes));
        if (piece.has_value()) {
          offset += static_cast<Offset>(piece->size());
        }
        return piece;
      });
}

std::optional<std::filesystem::path> DirectoryTreeUtil::normalize(
    const std::filesystem::path& path) {
  if (path.empty()) {
    return std::filesystem::path{};
  }
  if (path.is_absolute() || path.has_root_name() || path.has_root_directory()) {
    return std::nullopt;
  }

  const std::filesystem::path normal = path.lexically_normal();
  const auto first = normal.begin();
  if (first != normal.end() && *first == "..") {
    return std::nullopt;
  }

  // lexically_normal() leaves a path that collapsed to nothing as ".",
  // rather than empty; fold that back onto the root's own sentinel.
  return normal == "." ? std::filesystem::path{} : normal;
}

bool DirectoryTreeUtil::is_within(const std::filesystem::path& entry,
                                  const std::filesystem::path& directory) {
  const auto result = std::ranges::mismatch(directory, entry);
  return result.in1 == directory.end() && result.in2 != entry.end();
}

std::shared_ptr<const OpenedFile> DirectoryTreeUtil::memory_file(
    std::shared_ptr<const std::string> bytes,
    std::chrono::file_clock::time_point mtime) {
  return std::make_shared<const MemoryFile>(std::move(bytes), mtime);
}

}  // namespace makebelieve
