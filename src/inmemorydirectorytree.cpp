// SPDX-License-Identifier: MIT
#include "inmemorydirectorytree.hpp"

#include "directorytreeutil.hpp"
#include "path.hpp"

#include <stdexec/execution.hpp>

#include <cassert>
#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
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
  struct Directory {
    DirectoryInfo info;
    std::vector<Path> children;
  };

  struct Node {
    std::variant<Directory, StoredFile> value;
    // Position in the parent's children, unused for the root.
    std::size_t child_index = 0;

    [[nodiscard]] EntryInfo entry_info() const {
      if (const auto* dir = std::get_if<Directory>(&value)) {
        return dir->info;
      }
      return std::get<StoredFile>(value).info;
    }
  };

  using Entries = std::unordered_map<Path, Node>;

  std::unique_ptr<PathPool> m_pool = std::make_unique<PathPool>();
  Entries m_entries{{Path{}, Node{.value = Directory{}}}};

  // Guards m_pool and m_entries, shared for readers and exclusive for
  // mutators. A mutator releases it before notifying subscribers, so a
  // callback that reads back through the tree takes a fresh shared lock.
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
      const Path key = m_pool->intern(*normalized);

      const auto it = m_entries.find(key);
      assert((it == m_entries.end() ||
              !std::holds_alternative<Directory>(it->second.value)) &&
             "write_file() must not target an existing directory");

      if (it == m_entries.end()) {
        diff.changed_listings = {normalized->parent_path()};
        diff.changed_subtrees = {*normalized};
        add_entry(key, Node{.value = std::move(file)});
      } else {
        diff.changed_paths = {*normalized};
        it->second.value = std::move(file);
      }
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
      const Path key = m_pool->intern(*normalized);
      assert(!m_entries.contains(key) &&
             "make_directory() must not target an existing entry");

      diff.changed_listings = {normalized->parent_path()};
      diff.changed_subtrees = {*normalized};
      add_entry(key,
                Node{.value = Directory{.info = DirectoryInfo{.mtime = mtime},
                                        .children = {}}});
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
      const auto it = find_entry(*normalized);
      assert(it != m_entries.cend() &&
             "remove() must target an existing entry");

      // Everything beneath it is named too, though its subtree stands for
      // it, as a mount announces each path that goes.
      diff.changed_listings.insert(normalized->parent_path());
      const Path key = it->first;
      std::vector<Path> removed{key};
      for (std::size_t index = 0; index < removed.size(); ++index) {
        const Path current = removed[index];
        diff.changed_subtrees.insert(current.native());
        if (const auto* directory =
                std::get_if<Directory>(&m_entries.at(current).value)) {
          removed.insert(removed.end(), directory->children.begin(),
                         directory->children.end());
        }
      }

      auto& siblings =
          std::get<Directory>(m_entries.at(key.parent()).value).children;
      const std::size_t index = it->second.child_index;
      const Path last = siblings.back();
      siblings[index] = last;
      m_entries.at(last).child_index = index;
      siblings.pop_back();
      for (const Path current : removed) {
        m_entries.erase(current);
      }
      compact_if_sparse();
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
      const std::optional<Path> key = m_pool->find(*normalized);
      const auto it = key ? m_entries.find(*key) : m_entries.end();
      assert(it != m_entries.end() &&
             "set_mtime() must target an existing entry");
      if (auto* dir = std::get_if<Directory>(&it->second.value)) {
        // A directory's value is its entries, which this leaves alone, so
        // it is no change to announce.
        dir->info.mtime = mtime;
        return;
      } else {
        auto& file = std::get<StoredFile>(it->second.value);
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
    const auto it = find_entry(*normalized);
    if (it == m_entries.end()) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }
    return it->second.entry_info();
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
    const auto it = find_entry(*normalized);
    const auto* directory = it == m_entries.end()
                                ? nullptr
                                : std::get_if<Directory>(&it->second.value);
    if (directory == nullptr) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }

    std::vector<TreeEntry> entries;
    entries.reserve(directory->children.size());
    for (const Path child : directory->children) {
      entries.push_back({.name = std::filesystem::path(child.filename()),
                         .info = m_entries.at(child).entry_info()});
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
    const auto it = find_entry(*normalized);
    if (it == m_entries.end()) {
      return std::unexpected(
          std::make_error_code(std::errc::no_such_file_or_directory));
    }
    const auto* file = std::get_if<StoredFile>(&it->second.value);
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
  // No Path escapes the tree lock. Rebuild when most names have gone, so
  // replacing large snapshots does not retain every historical filename.
  // Keep some slack to avoid rebuilding small trees on every edit.
  void compact_if_sparse() {
    if (m_pool->size() <= 3 * m_entries.size() + 1024) {
      return;
    }
    auto pool = std::make_unique<PathPool>();
    Entries live;
    live.reserve(m_entries.size());
    for (const auto& [old, node] : m_entries) {
      const Path key = pool->intern(old.native());
      auto& copy = live.emplace(key, node).first->second;
      if (auto* dir = std::get_if<Directory>(&copy.value)) {
        for (Path& child : dir->children) {
          child = pool->intern(child.native());
        }
      }
    }
    m_entries.swap(live);
    m_pool.swap(pool);
  }

  [[nodiscard]] Entries::const_iterator find_entry(
      const std::filesystem::path& normalized) const {
    const std::optional<Path> key = m_pool->find(normalized);
    return key ? m_entries.find(*key) : m_entries.end();
  }

  void add_entry(Path key, Node node) {
    const auto parent = m_entries.find(key.parent());
    assert(parent != m_entries.end() &&
           std::holds_alternative<Directory>(parent->second.value) &&
           "The parent directory must already exist");
    auto& children = std::get<Directory>(parent->second.value).children;
    node.child_index = children.size();
    children.push_back(key);
    try {
      m_entries.emplace(key, std::move(node));
    } catch (...) {
      children.pop_back();
      throw;
    }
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
