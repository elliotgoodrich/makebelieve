// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace makebelieve {

/// When a @link BuildDirectoryTree builds an output without being asked: what
/// `mount --build=` sets for every output, and `%build` for one. Opening an
/// output builds it if it is not up to date, and waits, whichever is chosen.
enum class BuildMode : std::uint8_t {
  /// Never: an output is built only when opened while not up to date.
  requested,
  /// Once it has been opened, whenever its inputs change.
  predicted,
  /// As soon as it is declared, and whenever its inputs change.
  all,
  /// For a whole tree only, not a `%build`. As `requested`, but a build that
  /// fails stands until one of its inputs, or its rule, changes: opening its
  /// output meanwhile fails as that build did, rather than building it again -
  /// even an output with a mode of its own. For building everything once,
  /// where whatever reads a failing output should not run its command again.
  once,
};

/// Functions on a @link BuildMode, which as an enum can have none of its own.
struct BuildModeUtil {
  /// The mode @a name names, as `--build=` and `%build` spell it, or nullopt
  /// for anything else.
  [[nodiscard]] static constexpr std::optional<BuildMode> from_string(
      std::string_view name) {
    if (name == "requested") {
      return BuildMode::requested;
    }
    if (name == "predicted") {
      return BuildMode::predicted;
    }
    if (name == "all") {
      return BuildMode::all;
    }
    return std::nullopt;
  }
};

}  // namespace makebelieve
