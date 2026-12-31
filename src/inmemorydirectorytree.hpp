// SPDX-License-Identifier: MIT
#pragma once

#include "directorytree.hpp"
#include "path.hpp"

#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace makebelieve {

/// @class InMemoryDirectoryTree
/// A `DirectoryTree` held in memory, with manipulators to build and mutate
/// its contents directly. Each file holds bytes of its own, or reads through
/// another opened file it was given - a built output's file on disk, kept
/// open, say.
///
/// Thread-safe: readers (`status`/`ls`/`read`) run concurrently; mutators
/// serialise against them and each other. Change notifications are delivered
/// with no lock held, so a callback may read back through the tree - but a
/// concurrent mutation may by then have moved the tree past the state the diff
/// describes.
class InMemoryDirectoryTree : public DirectoryTree {
  // Pimpl idiom not really needed, but this class is used for testing
  // so the extra indirection isn't critical and pimpl allows us to avoid
  // some include directives in the header.
  class Impl;
  std::unique_ptr<Impl> m_impl;
  [[nodiscard]] bool needs_lookup(const Path&,
                                  const OpenContext&) const override {
    return false;
  }

 public:
  /// Creates a tree containing just an empty root directory.
  InMemoryDirectoryTree();

  ~InMemoryDirectoryTree() override;

  InMemoryDirectoryTree(const InMemoryDirectoryTree&) = delete;
  InMemoryDirectoryTree& operator=(const InMemoryDirectoryTree&) = delete;
  InMemoryDirectoryTree(InMemoryDirectoryTree&&) = delete;
  InMemoryDirectoryTree& operator=(InMemoryDirectoryTree&&) = delete;

  /// Creates or overwrites the file at @a path with @a content.
  /// @pre The parent directory of @a path exists.
  /// @pre @a path does not already name a directory.
  void write_file(const Path& path,
                  std::string_view content,
                  std::chrono::file_clock::time_point mtime =
                      std::chrono::file_clock::now());

  /// Creates or overwrites the file at @a path with what @a content reads,
  /// reported as @a info: its status, and the stat of an open of it, give
  /// @a info without asking @a content. Every open of this version shares
  /// @a content, which stays readable until the last of them has gone.
  /// @pre The parent directory of @a path exists.
  /// @pre @a path does not already name a directory.
  /// @pre @a content reads @a info's size of bytes, the same every time.
  void write_file(const Path& path,
                  std::shared_ptr<const OpenedFile> content,
                  FileInfo info);

  /// Creates an empty directory at @a path.
  /// @pre The parent directory of @a path exists.
  /// @pre No entry already exists at @a path.
  void make_directory(const Path& path,
                      std::chrono::file_clock::time_point mtime =
                          std::chrono::file_clock::now());

  /// Removes the file or directory at @a path. A directory is removed
  /// together with everything beneath it.
  /// @pre An entry exists at @a path.
  /// @pre @a path is not the root.
  void remove(const Path& path);

  /// Updates the mtime of the file or directory at @a path (the root,
  /// included) without touching its content or children.
  /// @pre @a path is the root, or an entry exists at @a path.
  void set_mtime(const Path& path, std::chrono::file_clock::time_point mtime);

  [[nodiscard]] std::expected<EntryInfo, std::error_code> status_sync(
      const Path& path,
      const OpenContext& context = {}) const;

  [[nodiscard]] std::expected<std::vector<TreeEntry>, std::error_code> ls_sync(
      const Path& path,
      const OpenContext& context = {}) const;

  /// Whether a directory is at @a path with nothing in it, without listing it.
  [[nodiscard]] bool is_empty_directory(const Path& path) const;

  /// status_sync(), as a sender, which completes as soon as it starts.
  [[nodiscard]] StatusSender status(Path path, const OpenContext& context = {})
      const override;

  /// ls_sync(), as a sender, which completes as soon as it starts.
  [[nodiscard]] ListSender ls(Path path,
                              const OpenContext& context = {}) const override;

  /// Shares the immutable bytes and metadata held by the file at @a path.
  [[nodiscard]] OpenSender open(Path path,
                                const OpenContext& context = {}) const override;

  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback)
      const override;
};

}  // namespace makebelieve
