// SPDX-License-Identifier: MIT
#pragma once

#include "directorytree.hpp"

#include <cstddef>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

namespace makebelieve {

class IoContext;

/// @class RealDirectoryTree
/// A concrete implementation of @link DirectoryTree that represents a real
/// directory on disk.
class RealDirectoryTree : public DirectoryTree {
  class Impl;
  std::unique_ptr<Impl> m_impl;

 public:
  /// Creates a `RealDirectoryTree` at @a root, watching it for changes
  /// through @a io once something subscribes; subscribers are called on
  /// @a io's thread. If @a root does not exist then construction still
  /// succeeds and every query fails with
  /// `std::errc::no_such_file_or_directory`.
  /// @pre @a io outlives this object.
  RealDirectoryTree(const std::filesystem::path& root, IoContext& io);

  /// @pre Not called from the thread of the `IoContext` it watches through.
  ~RealDirectoryTree() override;

  RealDirectoryTree(const RealDirectoryTree&) = delete;
  RealDirectoryTree& operator=(const RealDirectoryTree&) = delete;
  RealDirectoryTree(RealDirectoryTree&&) = delete;
  RealDirectoryTree& operator=(RealDirectoryTree&&) = delete;

  /// Returns entry at @a path, or an error_code when it is missing,
  /// unreachable, or escapes the root.
  [[nodiscard]] std::expected<EntryInfo, std::error_code> status_sync(
      const std::filesystem::path& path,
      const OpenContext& context = {}) const;

  /// Returns the children of @a path, or an error_code when it cannot be
  /// listed. An existing but empty directory yields an empty vector.
  [[nodiscard]] std::expected<std::vector<TreeEntry>, std::error_code> ls_sync(
      const std::filesystem::path& path,
      const OpenContext& context = {}) const;

  /// status_sync(), as a sender, which completes as soon as it starts.
  [[nodiscard]] StatusSender status(
      const std::filesystem::path& path,
      const OpenContext& context = {}) const override;

  /// ls_sync(), as a sender, which completes as soon as it starts.
  [[nodiscard]] ListSender ls(const std::filesystem::path& path,
                              const OpenContext& context = {}) const override;

  /// Pins the native file identity and reads on demand. Replacement by
  /// rename preserves the old handle; in-place writes are visible through it.
  [[nodiscard]] OpenSender open(const std::filesystem::path& path,
                                const OpenContext& context = {}) const override;

  /// Subscribes to changes in this object by calling @a callback and returns an
  /// RAII guard that will unsubscribe on destruction. Changes made once this
  /// returns are reported.
  /// @note Paths in the diff are relative to the tree root.
  /// @pre The returned object does not outlive this `DirectoryTree`, and this
  /// is not called from the thread of the `IoContext` it watches through.
  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback)
      const override;
};

}  // namespace makebelieve
