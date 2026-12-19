// SPDX-License-Identifier: MIT
#pragma once

#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace makebelieve {

/// A native filename code unit, a byte on Linux and a UTF-16 unit on Windows.
#ifdef _WIN32
using PathChar = wchar_t;
inline constexpr PathChar k_path_separator = L'\\';
#else
using PathChar = char;
inline constexpr PathChar k_path_separator = '/';
#endif

/// An owning path string in the platform's native encoding.
using PathString = std::basic_string<PathChar>;

/// A borrowed view of a native path or one of its components.
using PathName = std::basic_string_view<PathChar>;

/// All separators accepted when parsing a native path.
#ifdef _WIN32
inline constexpr PathName k_path_separators = L"\\/";
#else
inline constexpr PathName k_path_separators = "/";
#endif

/// A path whose native string can be borrowed without materializing a copy.
template <class T>
concept NativePathSource = requires(const T& path) {
  { path.native() } -> std::same_as<const PathString&>;
};

/// A canonical tree-relative path. Repeated and trailing separators and
/// dot components are discarded. Parent steps resolve to their ancestor.
/// Equal paths share one immutable entry for the
/// lifetime of the process. Copying, hashing and equality take constant time.
class Path {
  struct Segment {
    const Segment* parent;
    std::uint16_t length;
    std::uint16_t depth;
    // Followed by length native code units, without a terminator.
  };
  const Segment* m_segment = nullptr;

  explicit Path(const Segment* segment) : m_segment(segment) {}
  [[nodiscard]] Path append(Path path) const;
  struct Interner;
  static Interner& interner();

  friend std::size_t hash_value(Path path) noexcept {
    return std::hash<const void*>{}(path.m_segment);
  }

 public:
  /// The empty path, the root of the whole tree.
  Path() = default;
  bool operator==(const Path&) const = default;
  std::strong_ordering operator<=>(Path other) const noexcept;

  /// Parse UTF-8 from a manifest or command line. Reject rooted paths and
  /// attempts to step above the root.
  [[nodiscard]] static std::optional<Path> parse(std::string_view text);

  /// UTF-8 text and native strings denote tree-relative paths.
  template <class T>
    requires(std::convertible_to<const T&, std::string_view> ||
             std::convertible_to<const T&, PathName>)
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  Path(const T& text) : Path(Path{} / text) {}

  /// Drops the prefix up to and including ancestor.
  /// @pre This path is within ancestor.
  [[nodiscard]] Path relative_to(Path ancestor) const;

  /// Whether this is the root of the whole tree.
  [[nodiscard]] bool empty() const noexcept { return !m_segment; }

  /// Drops the last component, leaving the empty path unchanged.
  [[nodiscard]] Path parent() const noexcept {
    return empty() ? Path{} : Path(m_segment->parent);
  }
  /// The number of components from the root of the whole tree.
  [[nodiscard]] std::uint32_t depth() const noexcept {
    return empty() ? 0 : m_segment->depth;
  }
  /// The last component, empty only for the root.
  [[nodiscard]] PathName filename() const noexcept {
    return empty() ? PathName{}
                   : PathName(reinterpret_cast<const PathChar*>(m_segment + 1),
                              m_segment->length);
  }
  /// Whether this path is @a ancestor itself or lies beneath it.
  [[nodiscard]] bool is_within(Path ancestor) const noexcept;

  /// Returns an owning copy with native separators. Appends @a child if
  /// nonempty, so a lookup can try a filename without interning it.
  [[nodiscard]] PathString native(PathName child = {}) const;

  /// Writes the same string as native() into @a out, reusing its storage.
  /// @pre @a out is non-null and @a child does not refer into it.
  void load_native(PathString* out, PathName child = {}) const;

  /// Append a relative path, resolving dot components. Rooted inputs and
  /// attempts to step above the tree root throw std::invalid_argument.
  // Only an existing Path takes this overload. Text must resolve parent
  // steps against this path before it is interned.
  template <std::same_as<Path> T>
  [[nodiscard]] Path operator/(T path) const {
    return append(path);
  }
  template <class Char, std::size_t N>
    requires(std::same_as<Char, char> || std::same_as<Char, PathChar>)
  [[nodiscard]] Path operator/(const Char (&text)[N]) const {
    return *this /
           std::basic_string_view<Char>(text, text[N - 1] == 0 ? N - 1 : N);
  }
  [[nodiscard]] Path operator/(PathName path) const;
#ifdef _WIN32
  [[nodiscard]] Path operator/(std::string_view utf8) const;
#endif
  template <NativePathSource T>
  [[nodiscard]] Path operator/(const T& path) const {
    return *this / path.native();
  }

  /// Interns one nonempty component under parent.
  [[nodiscard]] static Path intern(Path parent, PathName name);
  [[nodiscard]] static Path intern(PathName path) { return path; }

  /// Looks up a component or relative path without inserting anything.
  /// A hit says nothing about whether a particular tree contains this path.
  [[nodiscard]] static std::optional<Path> find(Path parent, PathName name);
  [[nodiscard]] static std::optional<Path> find(PathName path);
  template <NativePathSource T>
  [[nodiscard]] static std::optional<Path> find(const T& path) {
    return find(path.native());
  }

  /// The longest already interned prefix, or the empty path for rooted input.
  [[nodiscard]] static Path longest_prefix(PathName path);
  template <NativePathSource T>
  [[nodiscard]] static Path longest_prefix(const T& path) {
    return longest_prefix(path.native());
  }

  /// Number of distinct (parent, name) pairs retained across the process.
  [[nodiscard]] static std::size_t component_count();
};

}  // namespace makebelieve

/// Hashes the identity of the interned entry. The hash is local to the process.
template <>
struct std::hash<makebelieve::Path> {
  std::size_t operator()(makebelieve::Path path) const noexcept {
    return hash_value(path);
  }
};

/// Formats a path with forward slashes (`{}`), with native separators
/// (`{:n}`) or as just its filename (`{:f}`). Preserves filename bytes on
/// Linux and converts UTF-16 to UTF-8 on Windows.
template <>
struct std::formatter<makebelieve::Path, char> {
  constexpr auto parse(std::format_parse_context& ctx) {
    auto it = ctx.begin();
    if (it != ctx.end() && (*it == 'n' || *it == 'f')) {
      mode = *it++;
    }
    if (it != ctx.end() && *it != '}') {
      throw std::format_error("Expected an empty path format, n or f");
    }
    return it;
  }

  std::format_context::iterator format(makebelieve::Path path,
                                       std::format_context& ctx) const;

 private:
  char mode = 0;
};
