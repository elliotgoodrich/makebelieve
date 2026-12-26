// SPDX-License-Identifier: MIT
#pragma once

#include "path.hpp"

#include <algorithm>
#include <compare>
#include <concepts>
#include <filesystem>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace makebelieve {

/// \struct Input
/// A path a command looked at, and so depends on: a file it read or got the
/// attributes of, on the file's content; a directory it got the attributes
/// of, on there being a directory there; a directory it listed, on its
/// entries too; and a path it found nothing at, on there being nothing there.
template <class Name>
struct BasicInput {
  Name path;

  /// Whether it listed the directory at `path`, and so depends on its
  /// entries, not just on there being a directory there.
  bool listed = false;

  BasicInput() = default;

  /// An input at @a path, listed if @a listed. Implicit, so a path, or
  /// anything a path is made from, stands for one it only looked at.
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  BasicInput(Name path, bool listed = false)
      : path(std::move(path)), listed(listed) {}

  /// As above, from whatever a path is made from, such as a string literal.
  template <typename Source>
    requires(!std::same_as<std::remove_cvref_t<Source>, Name> &&
             std::constructible_from<Name, const Source&>)
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  BasicInput(const Source& path, bool listed = false)
      : path(path), listed(listed) {}

  [[nodiscard]] friend bool operator==(const BasicInput&,
                                       const BasicInput&) = default;
  [[nodiscard]] friend auto operator<=>(const BasicInput&,
                                        const BasicInput&) = default;
};

using Input = BasicInput<Path>;
using ProcessInput = BasicInput<std::filesystem::path>;

/// The directory outputs are named under as inputs, which keeps them apart from
/// source files.
[[nodiscard]] inline const Path& output_root() {
  static const Path root = "@";
  return root;
}

/// @a output as an input of the builds that read it: `@/` and its path.
[[nodiscard]] inline Path as_input(const Path& output) {
  return output_root() / output;
}

/// The output @a input names, if it names one - or a directory of them -
/// rather than a source path: `@` for the root of the outputs, or `@/` and
/// the path.
[[nodiscard]] inline std::optional<Path> output_named_by(const Path& input) {
  if (!input.is_within(output_root())) {
    return std::nullopt;
  }
  return input.relative_to(output_root());
}

/// Sorts @a inputs by path and leaves each path once, listed if any of its
/// entries was.
template <class Name>
inline void merge_inputs(std::vector<BasicInput<Name>>& inputs) {
  std::ranges::sort(inputs, {}, &BasicInput<Name>::path);
  auto out = inputs.begin();
  for (auto it = inputs.begin(); it != inputs.end();) {
    BasicInput<Name> merged = std::move(*it);
    for (++it; it != inputs.end() && it->path == merged.path; ++it) {
      merged.listed = merged.listed || it->listed;
    }
    *out++ = std::move(merged);
  }
  inputs.erase(out, inputs.end());
}

}  // namespace makebelieve
