// SPDX-License-Identifier: MIT
#include "inmemorydirectorytree.hpp"

#include "directorytreeutil.hpp"

#include <stdexec/execution.hpp>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace makebelieve {

namespace {

// What @a content reads, reported as @a info without asking it.
class ReportedFile final : public OpenedFile {
  std::shared_ptr<const OpenedFile> m_content;
  FileInfo m_info;

 public:
  ReportedFile(std::shared_ptr<const OpenedFile> content, FileInfo info)
      : m_content(std::move(content)), m_info(info) {}

  [[nodiscard]] std::expected<FileInfo, std::error_code> stat() const override {
    return m_info;
  }

  [[nodiscard]] ReadSender read(Offset offset,
                                std::size_t size) const override {
    return m_content->read(offset, size);
  }
};

// A file as the tree holds it: what it reads, the version every open of it
// shares - which reports `info` - and `info` itself.
struct StoredFile {
  std::shared_ptr<const OpenedFile> content;
  std::shared_ptr<const OpenedFile> opened;
  FileInfo info;

  // Bytes of its own, which report themselves as they are.
  StoredFile(const std::shared_ptr<const std::string>& bytes,
             std::chrono::file_clock::time_point mtime)
      : content(DirectoryTreeUtil::memory_file(bytes, mtime)),
        opened(content),
        info{.size = bytes->size(), .mtime = mtime} {}

  // What @a read reads, reported as @a reported.
  StoredFile(std::shared_ptr<const OpenedFile> read, FileInfo reported)
      : content(std::move(read)),
        opened(std::make_shared<const ReportedFile>(content, reported)),
        info(reported) {}
};

}  // namespace

class InMemoryDirectoryTree::Impl {
  using Node = std::variant<DirectoryInfo, StoredFile>;

  static EntryInfo entry_info(const Node& node) {
    if (const auto* dir = std::get_if<DirectoryInfo>(&node)) {
      return *dir;
    }
    return std::get<StoredFile>(node).info;
  }

  std::map<std::filesystem::path, Node> m_entries{
      {std::filesystem::path{}, DirectoryInfo{}}};

  // Guards m_entries: shared for readers, exclusive for mutators. A mutator
  // releases it before notifying subscribers, so a callback that reads back
  // through the tree takes a fresh shared lock rather than deadlocking.
  mutable std::shared_mutex m_mutex;

  // Guards m_subscribers, held only to add, remove, or copy the callback list,
  // never across a callback. Separate from m_mutex so (un)subscribing does not
  // block the tree's readers.
  mutable std::mutex m_subscribers_mutex;
  mutable std::list<std::function<void(const DirectoryTreeDiff&)>>
      m_subscribers;

 public:
  void write_file(const std::filesystem::path& path, StoredFile file) {
    const std::optional<std::filesystem::path> normalized =
        DirectoryTreeUtil::normalize(path);
    assert(normalized.has_value() && !normalized->empty() &&
           "write_file() needs a path under the root");

    DirectoryTreeDiff diff;
    {
      const std::unique_lock lock(m_mutex);
      assert(parent_is_directory(*normalized) &&
             "write_file()'s parent directory must already exist");

      const auto it = m_entries.find(*normalized);
      assert((it == m_entries.end() ||
              !std::holds_alternative<DirectoryInfo>(it->second)) &&
             "write_file() must not target an existing directory");

      if (it == m_entries.end()) {
        diff.changed_listings = {normalized->parent_path()};
        diff.changed_subtrees = {*normalized};
      } else {
        diff.changed_paths = {*normalized};
      }
      m_entries.insert_or_assign(*normalized, std::move(file));
    }
    notify_subscribers(diff);
  }

  void make_directory(const std::filesystem::path& path,
                      std::chrono::file_clock::time_point mtime) {
    const std::optional<std::filesystem::path> normalized =
        DirectoryTreeUtil::normalize(path);
    assert(normalized.has_value() && !normalized->empty() &&
           "make_directory() needs a path under the root");

    DirectoryTreeDiff diff;
    {
      const std::unique_lock lock(m_mutex);
      assert(parent_is_directory(*normalized) &&
             "make_directory()'s parent directory must already exist");
      assert(!m_entries.contains(*normalized) &&
             "make_directory() must not target an existing entry");

      diff.changed_listings = {normalized->parent_path()};
      diff.changed_subtrees = {*normalized};
      m_entries[*normalized] = DirectoryInfo{.mtime = mtime};
    }
    notify_subscribers(diff);
  }

  void remove(const std::filesystem::path& path) {
    const std::optional<std::filesystem::path> normalized =
        DirectoryTreeUtil::normalize(path);
    assert(normalized.has_value() && !normalized->empty() &&
           "remove() must not target the root");

    DirectoryTreeDiff diff;
    {
      const std::unique_lock lock(m_mutex);
      assert(m_entries.contains(*normalized) &&
             "remove() must target an existing entry");

      // Everything beneath it is named too, though its subtree stands for
      // it, as a mount announces each path that goes.
      diff.changed_listings.insert(normalized->parent_path());
      for (auto it = m_entries.begin(); it != m_entries.end();) {
        if (it->first == *normalized ||
            DirectoryTreeUtil::is_within(it->first, *normalized)) {
          diff.changed_subtrees.insert(it->first);
          it = m_entries.erase(it);
        } else {
          ++it;
        }
      }
    }
    notify_subscribers(diff);
  }

  void set_mtime(const std::filesystem::path& path,
                 std::chrono::file_clock::time_point mtime) {
    const std::optional<std::filesystem::path> normalized =
        DirectoryTreeUtil::normalize(path);
    assert(normalized.has_value() && "set_mtime() must not escape the root");

    DirectoryTreeDiff diff;
    {
      const std::unique_lock lock(m_mutex);
      const auto it = m_entries.find(*normalized);
      assert(it != m_entries.end() &&
             "set_mtime() must target an existing entry");
      if (auto* dir = std::get_if<DirectoryInfo>(&it->second)) {
        // A directory's value is its entries, which this leaves alone, so
        // it is no change to announce.
        dir->mtime = mtime;
        return;
      } else {
        auto& file = std::get<StoredFile>(it->second);
        if (file.info.mtime != mtime) {
          file = StoredFile(file.content,
                            FileInfo{.size = file.info.size, .mtime = mtime});
        }
      }

      diff.changed_paths = {*normalized};
    }
    notify_subscribers(diff);
  }

  [[nodiscard]] std::expected<EntryInfo, std::error_code> status(
      const std::filesystem::path& path) const {
    const std::optional<std::filesystem::path> normalized =
        DirectoryTreeUtil::normalize(path);
    if (!normalized.has_value()) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }

    const std::shared_lock lock(m_mutex);
    const auto it = m_entries.find(*normalized);
    if (it == m_entries.end()) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }
    return entry_info(it->second);
  }

  [[nodiscard]] std::expected<std::vector<TreeEntry>, std::error_code> ls(
      const std::filesystem::path& path) const {
    const std::optional<std::filesystem::path> normalized =
        DirectoryTreeUtil::normalize(path);
    if (!normalized.has_value()) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }

    const std::shared_lock lock(m_mutex);
    const auto it = m_entries.find(*normalized);
    if (it == m_entries.end() ||
        !std::holds_alternative<DirectoryInfo>(it->second)) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }

    // entry_path != *normalized excludes the root from its own listing: ""
    // is its own parent_path(), which every other entry's key is exempt
    // from (a child's key is always strictly longer than its parent's).
    std::vector<TreeEntry> entries;
    for (const auto& [entry_path, node] : m_entries) {
      if (entry_path != *normalized &&
          entry_path.parent_path() == *normalized) {
        entries.push_back(
            {.name = entry_path.filename(), .info = entry_info(node)});
      }
    }
    return entries;
  }

  [[nodiscard]] std::expected<std::shared_ptr<const OpenedFile>,
                              std::error_code>
  open_file(const std::filesystem::path& path) const {
    const std::optional<std::filesystem::path> normalized =
        DirectoryTreeUtil::normalize(path);
    if (!normalized.has_value()) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }

    const std::shared_lock lock(m_mutex);
    const auto it = m_entries.find(*normalized);
    if (it == m_entries.end()) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }
    const auto* file = std::get_if<StoredFile>(&it->second);
    if (file == nullptr) {
      return std::unexpected(std::make_error_code(std::errc::is_a_directory));
    }
    return file->opened;
  }

  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback) const {
    const std::lock_guard lock(m_subscribers_mutex);
    const auto it = m_subscribers.emplace(m_subscribers.end(), callback);
    return Subscription([this, it] {
      const std::lock_guard lock(m_subscribers_mutex);
      m_subscribers.erase(it);
    });
  }

 private:
  [[nodiscard]] bool parent_is_directory(
      const std::filesystem::path& normalized) const {
    const auto it = m_entries.find(normalized.parent_path());
    return it != m_entries.end() &&
           std::holds_alternative<DirectoryInfo>(it->second);
  }

  // Invokes every registered callback with @a diff, from a copy of the list
  // taken under m_subscribers_mutex so a callback may (un)subscribe while it
  // runs. Must be called with m_mutex unlocked, so a callback can read the
  // tree.
  void notify_subscribers(const DirectoryTreeDiff& diff) const {
    std::vector<std::function<void(const DirectoryTreeDiff&)>> callbacks;
    {
      const std::lock_guard lock(m_subscribers_mutex);
      callbacks.assign(m_subscribers.cbegin(), m_subscribers.cend());
    }
    for (const std::function<void(const DirectoryTreeDiff&)>& callback :
         callbacks) {
      callback(diff);
    }
  }
};

InMemoryDirectoryTree::InMemoryDirectoryTree()
    : m_impl(std::make_unique<Impl>()) {}

InMemoryDirectoryTree::~InMemoryDirectoryTree() = default;

void InMemoryDirectoryTree::write_file(
    const std::filesystem::path& path,
    std::string_view content,
    std::chrono::file_clock::time_point mtime) {
  m_impl->write_file(
      path, StoredFile(std::make_shared<const std::string>(content), mtime));
}

void InMemoryDirectoryTree::write_file(
    const std::filesystem::path& path,
    std::shared_ptr<const OpenedFile> content,
    FileInfo info) {
  m_impl->write_file(path, StoredFile(std::move(content), info));
}

void InMemoryDirectoryTree::make_directory(
    const std::filesystem::path& path,
    std::chrono::file_clock::time_point mtime) {
  m_impl->make_directory(path, mtime);
}

void InMemoryDirectoryTree::remove(const std::filesystem::path& path) {
  m_impl->remove(path);
}

void InMemoryDirectoryTree::set_mtime(
    const std::filesystem::path& path,
    std::chrono::file_clock::time_point mtime) {
  m_impl->set_mtime(path, mtime);
}

std::expected<EntryInfo, std::error_code> InMemoryDirectoryTree::status_sync(
    const std::filesystem::path& path,
    const OpenContext& /*context*/) const {
  return m_impl->status(path);
}

std::expected<std::vector<TreeEntry>, std::error_code>
InMemoryDirectoryTree::ls_sync(const std::filesystem::path& path,
                               const OpenContext& /*context*/) const {
  return m_impl->ls(path);
}

StatusSender InMemoryDirectoryTree::status(const std::filesystem::path& path,
                                           const OpenContext& context) const {
  return stdexec::just() | stdexec::then([this, path, context] {
           return status_sync(path, context);
         });
}

ListSender InMemoryDirectoryTree::ls(const std::filesystem::path& path,
                                     const OpenContext& context) const {
  return stdexec::just() | stdexec::then([this, path, context] {
           return ls_sync(path, context);
         });
}

OpenSender InMemoryDirectoryTree::open(const std::filesystem::path& path,
                                       const OpenContext&) const {
  return stdexec::just() |
         stdexec::then([this, path] { return m_impl->open_file(path); });
}

Subscription InMemoryDirectoryTree::subscribe_to_changes(
    const std::function<void(const DirectoryTreeDiff&)>& callback) const {
  return m_impl->subscribe_to_changes(callback);
}

}  // namespace makebelieve
