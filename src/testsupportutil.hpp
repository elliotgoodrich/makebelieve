// SPDX-License-Identifier: MIT
#pragma once

#include "commandrunner.hpp"
#include "directorytree.hpp"
#include "testsupport.hpp"

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <vector>

// Compiled once here, as testsupport.hpp's doubles are, for the same reason.

namespace makebelieve {

class InMemoryDirectoryTree;

/// @class TestSupportUtil
/// Provides a namespace for helpers shared between tests.
struct TestSupportUtil {
  /// @a opened, with each file it opens read through @a read instead.
  [[nodiscard]] static OpenSender read_through(OpenSender opened,
                                               WrappedFile::Reader read);

  /// What @a look completes with, waited for on this thread with @a stop as
  /// its stop token, or nothing if it is stopped.
  [[nodiscard]] static std::optional<std::expected<EntryInfo, std::error_code>>
  await_look(StatusSender look, stdexec::inplace_stop_token stop = {});

  /// As above, for a listing.
  [[nodiscard]] static std::optional<
      std::expected<std::vector<TreeEntry>, std::error_code>>
  await_look(ListSender look, stdexec::inplace_stop_token stop = {});

  /// Whether @a look completes as soon as it is started.
  /// @pre It does - or never completes, which leaks it.
  [[nodiscard]] static bool completes_at_once(StatusSender look);

  /// As above, for a listing.
  [[nodiscard]] static bool completes_at_once(ListSender look);

  /// A build that has already finished with @a result, completing as soon as
  /// it is started.
  [[nodiscard]] static BuildSender finished(BuildResult result);

  /// Adds to @a tree the content trees are compared over: `hello.txt`,
  /// `empty.txt`, `binary.bin`, `sub/nested.txt` and the empty directory
  /// `sub/deeper`.
  static void write_sample(InMemoryDirectoryTree& tree);

  /// As above, beneath the existing directory @a root.
  /// @throws std::system_error if an entry cannot be written.
  static void write_sample(const std::filesystem::path& root);

  /// The names of @a entries in order, as a listing's own is unspecified.
  [[nodiscard]] static std::vector<std::string> sorted_names(
      const std::vector<TreeEntry>& entries);
};

}  // namespace makebelieve
