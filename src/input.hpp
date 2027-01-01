// SPDX-License-Identifier: MIT
#pragma once

#include "path.hpp"

#include <algorithm>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace makebelieve {

/// \struct Seen
/// What a command saw at a path, taken no later than it could read anything
/// there, so what it read is no older than this says.
struct Seen {
  enum class Kind : std::uint8_t {
    /// A file, with @link mtime and @link size.
    file,

    /// A directory.
    directory,

    /// Something, of which the command was told no more than its name.
    present,

    /// Nothing was there.
    missing,

    /// One thing at one time and another later, or something that cannot be
    /// told well enough to know whether it changes, so it matches nothing.
    changed,
  };

  Kind kind = Kind::missing;

  /// For a file; zero otherwise.
  std::chrono::file_clock::time_point mtime;
  std::uint64_t size = 0;

  /// Whether something was there, and did not change.
  [[nodiscard]] bool is_there() const {
    return kind != Kind::missing && kind != Kind::changed;
  }

  /// What a command that saw both @a one and @a other at one path saw, either
  /// being nothing if it is not known.
  [[nodiscard]] static std::optional<Seen> both(
      const std::optional<Seen>& one,
      const std::optional<Seen>& other) {
    return one
        .transform([&other](const Seen& seen) {
          const Seen also = other.value_or(seen);
          if (also == seen || (also.kind == Kind::present && seen.is_there())) {
            return seen;
          }
          return seen.kind == Kind::present && also.is_there()
                     ? also
                     : Seen{.kind = Kind::changed};
        })
        .or_else([&other] { return other; });
  }

  [[nodiscard]] friend bool operator==(const Seen&, const Seen&) = default;
};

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

  /// What it saw there, if that is known. Not part of what it depends on, so
  /// not compared.
  std::optional<Seen> seen;

  BasicInput() = default;

  /// An input at @a path, listed if @a listed, where it saw @a seen. Implicit,
  /// so a path, or anything a path is made from, stands for one it only looked
  /// at.
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  BasicInput(Name path,
             bool listed = false,
             std::optional<Seen> seen = std::nullopt)
      : path(std::move(path)), listed(listed), seen(seen) {}

  /// As above, from whatever a path is made from, such as a string literal.
  template <typename Source>
    requires(!std::same_as<std::remove_cvref_t<Source>, Name> &&
             std::constructible_from<Name, const Source&>)
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  BasicInput(const Source& path,
             bool listed = false,
             std::optional<Seen> seen = std::nullopt)
      : path(path), listed(listed), seen(seen) {}

  [[nodiscard]] friend bool operator==(const BasicInput& a,
                                       const BasicInput& b) {
    return a.path == b.path && a.listed == b.listed;
  }
};

using Input = BasicInput<Path>;
using ProcessInput = BasicInput<std::filesystem::path>;

/// Sorts @a inputs by path and leaves each path once, listed if any of its
/// entries was, with what was seen there each time.
template <class Name>
inline void merge_inputs(std::vector<BasicInput<Name>>& inputs) {
  std::ranges::sort(inputs, {}, &BasicInput<Name>::path);
  auto out = inputs.begin();
  for (auto it = inputs.begin(); it != inputs.end();) {
    BasicInput<Name> merged = std::move(*it);
    for (++it; it != inputs.end() && it->path == merged.path; ++it) {
      merged.listed = merged.listed || it->listed;
      merged.seen = Seen::both(merged.seen, it->seen);
    }
    *out++ = std::move(merged);
  }
  inputs.erase(out, inputs.end());
}

}  // namespace makebelieve
