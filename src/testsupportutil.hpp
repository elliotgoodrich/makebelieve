// SPDX-License-Identifier: MIT
#pragma once

#include "commandrunner.hpp"
#include "directorytree.hpp"
#include "testsupport.hpp"

#include <expected>
#include <optional>
#include <system_error>
#include <vector>

// Compiled once here, as testsupport.hpp's doubles are, for the same reason.

namespace makebelieve {

/// @class TestSupportUtil
/// Provides a namespace for helpers that drive senders in tests.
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
};

}  // namespace makebelieve
