// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <filesystem>
#include <format>
#include <functional>
#include <memory_resource>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

namespace makebelieve {

/// A native filename code unit, a byte on Linux and a UTF-16 unit on Windows.
using PathChar = std::filesystem::path::value_type;

/// A borrowed view of a native path component.
using PathName = std::basic_string_view<PathChar>;

class ScopedPath;

/// @class Path
/// A tree-relative path held by a PathPool. Paths with a common prefix share
/// its components. Copying, hashing and testing for equality take constant
/// time, regardless of the number of components.
///
/// Two nonempty paths compare equal only if they name the same entry in the
/// same pool. The pool must outlive the path, its copies and any views into
/// it. Use native() to keep a path beyond the lifetime of its pool.
class Path {
  struct Segment {
    const Segment* parent;
    std::uint16_t length;
    std::uint16_t depth;
    // Followed by length native code units, without a terminator.
  };
  const Segment* m_segment = nullptr;

  explicit Path(const Segment* segment) : m_segment(segment) {}
  friend class PathPool;
  friend struct std::hash<Path>;
  friend struct std::less<Path>;

 public:
  /// The empty path, the root of the whole tree.
  Path() = default;
  bool operator==(const Path&) const = default;

  /// Whether this is the root of the whole tree.
  [[nodiscard]] bool empty() const noexcept { return !m_segment; }

  /// Drops the last component, leaving the empty path unchanged. The parent
  /// of a child pool's root belongs to the enclosing pool.
  [[nodiscard]] Path parent() const noexcept {
    return empty() ? Path{} : Path(m_segment->parent);
  }
  /// The number of components from the root of the whole tree.
  [[nodiscard]] std::uint32_t depth() const noexcept {
    return empty() ? 0 : m_segment->depth;
  }
  /// The last component, empty for the root or after a trailing separator.
  [[nodiscard]] PathName filename() const noexcept {
    return empty() ? PathName{}
                   : PathName(reinterpret_cast<const PathChar*>(m_segment + 1),
                              m_segment->length);
  }
  /// Whether this path is @a ancestor itself or lies beneath it.
  [[nodiscard]] bool is_within(Path ancestor) const noexcept;

  /// Returns an owning copy with native separators. Appends @a child if
  /// nonempty, so a lookup can try a filename without adding it to the pool.
  [[nodiscard]] std::filesystem::path native(PathName child = {}) const;
};

/// @class PathPool
/// Owns a tree of immutable path components. Interning a path adds only the
/// components missing from the tree. Lookups and insertions may run
/// concurrently and leave existing paths valid until the pool is destroyed.
///
/// Paths are relative to root(). Repeated separators count as one and a
/// trailing separator gives an empty final component. The caller decides
/// whether to resolve `.` and `..` or fold case before interning. A component
/// longer than 65,535 native code units or a depth greater than 65,535
/// causes insertion to throw `std::length_error`.
///
/// A child pool lets a temporary subtree share a prefix with longer-lived
/// paths. In this example only `src` survives the inner scope.
/// @code
/// PathPool paths;
/// auto src = paths / "src";
/// {
///   PathPool tmp(src, "scratch");
///   auto file = tmp / "result.txt";
/// }
/// @endcode
class PathPool {
  mutable std::shared_mutex m_mutex;
  std::pmr::monotonic_buffer_resource m_storage;
  std::vector<Path> m_slots;
  std::size_t m_count = 0;
  Path m_root;
  PathPool* m_parent_pool = nullptr;
  // Live child roots reserve names without interning them in this pool.
  std::vector<Path> m_subtrees;

  static std::size_t slot(const std::vector<Path>& slots,
                          Path parent,
                          PathName name);
  Path insert(Path parent, PathName name);
  void check_parent(Path parent) const;
  void check_available(Path parent, PathName name) const;
  std::optional<Path> lookup(const std::filesystem::path& path,
                             bool partial) const;

 public:
  /// Starts an empty tree rooted at `Path{}`.
  PathPool() = default;

  /// Reserves @a name beneath @a parent and owns the resulting subtree.
  /// The enclosing pool cannot intern that name or find paths in the subtree.
  /// Throws `std::invalid_argument` if @a name is empty, contains a separator
  /// or is already interned or reserved beneath @a parent.
  /// @pre The pool owning @a parent outlives this pool.
  PathPool(ScopedPath parent, PathName name);

  /// Releases the components and any reservation in the enclosing pool.
  /// Leaves the filesystem untouched.
  ~PathPool();

  /// The starting path for lookups and insertions in this pool.
  [[nodiscard]] ScopedPath root() &;

  /// Interns the single component @a name beneath root().
  [[nodiscard]] ScopedPath operator/(PathName name) &;
#ifdef _WIN32
  /// Creates a child pool with its root name given as UTF-8.
  PathPool(ScopedPath parent, std::string_view utf8);

  /// Interns the UTF-8 component @a utf8 beneath root().
  [[nodiscard]] ScopedPath operator/(std::string_view utf8) &;
#endif

  /// Returns the entry for @a name beneath @a parent, adding it if missing.
  /// An empty @a parent means root(). Throws `std::invalid_argument` for a
  /// foreign parent, an empty name, a separator or a reserved name.
  [[nodiscard]] Path intern(Path parent, PathName name);

  /// Interns each component of @a path in turn. Returns root() for an empty
  /// path. Throws `std::invalid_argument` for a rooted path or a reserved name.
  [[nodiscard]] Path intern(const std::filesystem::path& path);

  /// Looks up @a name beneath @a parent, or beneath root() if @a parent is
  /// empty. Returns nothing on a miss and adds no entries.
  [[nodiscard]] std::optional<Path> find(Path parent, PathName name) const;

  /// Looks up @a path without inserting it. Returns nothing if @a path is
  /// rooted or any component is missing.
  [[nodiscard]] std::optional<Path> find(
      const std::filesystem::path& path) const;

  /// The longest prefix of @a path already interned, starting at root().
  /// Returns the empty path for a rooted input.
  [[nodiscard]] Path longest_prefix(const std::filesystem::path& path) const;

  /// The number of components owned by this pool, including its root if
  /// nonempty and excluding the components owned by child pools.
  [[nodiscard]] std::size_t size() const;
};

/// @class ScopedPath
/// A Path that also remembers which pool to use when appending components.
/// Copying it into a Path keeps its identity and borrows the same storage.
class ScopedPath : public Path {
  friend class PathPool;
  PathPool* m_pool;
  ScopedPath(Path path, PathPool& pool) : Path(path), m_pool(&pool) {}

 public:
  /// Interns the single component @a name beneath this path in the same pool.
  [[nodiscard]] ScopedPath operator/(PathName name) const;
#ifdef _WIN32
  /// As above, with the component given as UTF-8.
  [[nodiscard]] ScopedPath operator/(std::string_view utf8) const;
#endif
};

}  // namespace makebelieve

/// Hashes the identity of the interned entry. The hash is local to the process.
template <>
struct std::hash<makebelieve::Path> {
  std::size_t operator()(makebelieve::Path path) const noexcept {
    return std::hash<const void*>{}(path.m_segment);
  }
};

/// Orders paths component by component so each subtree is contiguous.
/// Breaks ties between equally named siblings in different pools by identity.
template <>
struct std::less<makebelieve::Path> {
  bool operator()(makebelieve::Path a, makebelieve::Path b) const noexcept;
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

/// Formats a ScopedPath in the same way as a Path.
template <>
struct std::formatter<makebelieve::ScopedPath, char>
    : std::formatter<makebelieve::Path, char> {};
