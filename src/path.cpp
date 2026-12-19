// SPDX-License-Identifier: MIT
#include "path.hpp"

#include <boost_unordered.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <ranges>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#elif defined(__GLIBC__)
#include <malloc.h>
#endif

namespace makebelieve {
namespace {

#ifdef _WIN32
constexpr PathName k_dot_name = L".";
constexpr PathName k_parent_name = L"..";
#else
constexpr PathName k_dot_name = ".";
constexpr PathName k_parent_name = "..";
#endif

bool has_root(PathName path) {
#ifdef _WIN32
  // Drive-relative paths such as C:foo also name a root.
  if (path.size() >= 2 && path[1] == L':' &&
      ((path[0] >= L'A' && path[0] <= L'Z') ||
       (path[0] >= L'a' && path[0] <= L'z'))) {
    return true;
  }
#endif
  return !path.empty() && k_path_separators.contains(path.front());
}

#ifdef _WIN32
PathString wide_path(std::string_view utf8) {
  if (utf8.empty()) {
    return {};
  }
  if (utf8.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    throw std::length_error("Path too long");
  }
  // UTF-16 needs at most one code unit per input byte.
  PathString wide(utf8.size(), L'\0');
  const int size = static_cast<int>(utf8.size());
  const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                         utf8.data(), size, wide.data(), size);
  if (length == 0) {
    throw std::invalid_argument("Invalid UTF-8 path");
  }
  wide.resize(length);
  return wide;
}
#endif

// Skip repeated separators and dot components before interning or lookup.
template <class Visit>
bool split(PathName text, Visit visit) {
  while (!text.empty()) {
    const auto end = text.find_first_of(k_path_separators);
    const PathName name = text.substr(0, end);
    if (!name.empty() && name != k_dot_name &&
        (has_root(name) || !visit(name))) {
      return false;
    }
    if (end == PathName::npos) {
      break;
    }
    text.remove_prefix(end + 1);
  }
  return true;
}

// Most lookups need only one pass. Resolve parent steps before visiting
// anything so skipped prefixes and invalid names never enter the interner.
template <class Visit>
bool normalized(Path& base, PathName text, Visit visit) {
  if (has_root(text)) {
    return false;
  }
  if (!text.contains(k_parent_name)) {
    return split(text, visit);
  }
  std::vector<PathName> parts;
  if (!split(text, [&](PathName name) {
        if (name == k_parent_name) {
          if (!parts.empty()) {
            parts.pop_back();
          } else if (base.empty()) {
            return false;
          } else {
            base = base.parent();
          }
        } else {
          parts.push_back(name);
        }
        return true;
      })) {
    return false;
  }
  return std::ranges::all_of(parts, visit);
}

template <class Visit>
bool components(const Path& path, Visit visit) {
  // Walk parent links once, then emit the components in forward order.
  std::array<PathName, 32> local;
  std::vector<PathName> deep;
  const std::uint32_t depth = path.depth();
  PathName* parts = local.data();
  if (depth > local.size()) {
    deep.resize(depth);
    parts = deep.data();
  }
  Path at = path;
  for (std::uint32_t i = depth; i > 0; --i) {
    // Borrowed from a segment that path keeps alive.
    parts[i - 1] = at.filename();
    at = at.parent();
  }
  for (std::uint32_t i = 0; i < depth; ++i) {
    if (!visit(parts[i])) {
      return false;
    }
  }
  return true;
}

void check_component(PathName name) {
  if (name.empty() || has_root(name) || name == k_dot_name ||
      name == k_parent_name ||
      name.find_first_of(k_path_separators) != PathName::npos) {
    throw std::invalid_argument("Expected one path component");
  }
}

}  // namespace

struct Path::Interner {
  // Look up a borrowed name without allocating a segment on a miss.
  struct Key {
    const Segment* parent;
    PathName name;

    bool operator==(const Segment* segment) const noexcept {
      return parent == segment->parent && name == segment->filename();
    }
  };

  struct SegmentHash final {
    using is_transparent = void;

    std::size_t operator()(Key key) const noexcept {
      const std::size_t hash = std::hash<const void*>{}(key.parent);
      return std::hash<PathName>{}(key.name) ^ (hash + (hash >> 5));
    }

    std::size_t operator()(const Segment* segment) const noexcept {
      return (*this)(
          Key{.parent = segment->parent, .name = segment->filename()});
    }
  };

  std::shared_mutex m_mutex;
  bool m_warned = false;
  boost::unordered_flat_set<const Segment*, SegmentHash, std::equal_to<>>
      m_segments;

  [[nodiscard]] std::optional<Path> find(const Path& parent,
                                         PathName name) const {
    const auto it =
        m_segments.find(Key{.parent = parent.m_segment, .name = name});
    if (it == m_segments.end()) {
      return std::nullopt;
    }
    return Path(*it);
  }

  Path insert(const Path& parent, PathName name);
  template <class T>
  Path append(Path current, const T& path);
  std::optional<Path> lookup(PathName path, bool partial);
};

Path::Interner& Path::interner() {
  // Static containers can acquire paths after construction and release them
  // during shutdown. Keep the table available for those final releases.
  static Interner& table = *new Interner;
  return table;
}

void Path::release_last(const Segment* segment) noexcept {
  Interner& table = interner();
  std::unique_lock lock(table.m_mutex);
  // A lookup may have acquired another reference before we got the lock.
  // Drop the child's reference to its parent iteratively, even for deep paths.
  while (segment &&
         segment->references.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    const Segment* parent = segment->parent;
    table.m_segments.erase(segment);
    std::destroy_at(segment);
    ::operator delete(const_cast<Segment*>(segment));
    segment = parent;
  }
  // Return excess buckets after large temporary trees disappear. Leave
  // headroom to avoid reallocating on every insert/erase pair.
  const std::size_t capacity = table.m_segments.bucket_count();
  if (capacity > 4096 && table.m_segments.size() < capacity / 8) {
    try {
      table.m_segments.rehash(table.m_segments.size() * 2);
    } catch (const std::bad_alloc&) {
      // Shrinking is optional and a destructor must not throw.
      return;
    }
#if defined(__GLIBC__)
    // glibc can retain the freed segments in its arenas. Only trim after
    // a large contraction and never hold the interner lock while doing it.
    if (capacity > 16384) {
      lock.unlock();
      malloc_trim(0);
    }
#endif
  }
}

std::optional<Path> Path::parse(std::string_view text) {
  try {
    return Path(text);
  } catch (const std::invalid_argument&) {
    return std::nullopt;
  }
}

Path Path::append(const Path& path) const {
  return empty() ? path : interner().append(*this, path);
}

Path Path::operator/(PathName path) const {
  return interner().append(*this, path);
}

#ifdef _WIN32
Path Path::operator/(std::string_view utf8) const {
  return *this / wide_path(utf8);
}
#endif

const Path::Segment* Path::at_depth(std::uint32_t depth) const noexcept {
  const Segment* segment = m_segment;
  while (segment && segment->depth > depth) {
    segment = segment->parent;
  }
  return segment;
}

bool Path::is_within(const Path& ancestor) const noexcept {
  return at_depth(ancestor.depth()) == ancestor.m_segment;
}

Path Path::relative_to(const Path& ancestor) const {
  if (ancestor.empty()) {
    return *this;
  }
  if (!is_within(ancestor)) {
    throw std::invalid_argument("Expected a path beneath the ancestor");
  }
  std::vector<PathName> names;
  names.reserve(depth() - ancestor.depth());
  for (const Segment* at = m_segment; at != ancestor.m_segment;
       at = at->parent) {
    names.push_back(at->filename());
  }
  Path result;
  Interner& table = interner();
  const std::unique_lock lock(table.m_mutex);
  for (const PathName name : std::views::reverse(names)) {
    result = table.insert(result, name);
  }
  return result;
}

PathString Path::native(PathName child) const {
  PathString result;
  load_native(&result, child);
  return result;
}

void Path::load_native(PathString* out, PathName child) const {
  if (empty()) {
    out->assign(child);
    return;
  }
  std::size_t length = depth() - 1;
  if (!child.empty()) {
    length += 1 + child.size();
  }
  for (const Segment* p = m_segment; p; p = p->parent) {
    length += p->filename().size();
  }
  out->resize_and_overwrite(
      length, [this, length, child](PathChar* data, std::size_t) {
        PathChar* end = data + length;
        if (!child.empty()) {
          end = std::ranges::copy_backward(child, end).out;
          *--end = k_path_separator;
        }
        for (const Segment* p = m_segment; p; p = p->parent) {
          end = std::ranges::copy_backward(p->filename(), end).out;
          if (p->parent) {
            *--end = k_path_separator;
          }
        }
        return length;
      });
}

Path Path::Interner::insert(const Path& parent, PathName name) {
  if (std::optional<Path> existing = find(parent, name)) {
    return std::move(*existing);
  }
  static_assert(sizeof(void*) != 8 || sizeof(Segment) == 16);
  if (name.size() > std::numeric_limits<std::uint16_t>::max() ||
      name.size() >
          (std::numeric_limits<std::size_t>::max() - sizeof(Segment)) /
              sizeof(PathChar) ||
      parent.depth() == std::numeric_limits<std::uint16_t>::max()) {
    throw std::length_error("Path exceeds segment limits");
  }
  const auto bytes = name.size() * sizeof(PathChar);
  auto* storage = ::operator new(sizeof(Segment) + bytes);
  auto* segment =
      std::construct_at(static_cast<Segment*>(storage), parent.m_segment,
                        static_cast<std::uint16_t>(name.size()),
                        static_cast<std::uint16_t>(parent.depth() + 1));
  // The name follows the segment, so this writes no Segment.
  std::memcpy(static_cast<void*>(segment + 1), name.data(), bytes);
  try {
    m_segments.insert(segment);
  } catch (...) {
    std::destroy_at(segment);
    ::operator delete(storage);
    throw;
  }
  if (segment->parent) {
    segment->parent->retain();
  }
  constexpr std::size_t k_component_warning_threshold = 1'000'000;
  if (!m_warned && m_segments.size() == k_component_warning_threshold) {
    m_warned = true;
    std::fprintf(stderr, "makebelieve: warning: %zu live path components.\n",
                 m_segments.size());
  }
  return Path(segment);
}

Path Path::intern(const Path& parent, PathName name) {
  check_component(name);
  Interner& table = interner();
  const std::unique_lock lock(table.m_mutex);
  return table.insert(parent, name);
}

template <class T>
Path Path::Interner::append(Path current, const T& path) {
  if (path.empty()) {
    return current;
  }
  const std::unique_lock lock(m_mutex);
  const auto add = [&](PathName name) {
    current = insert(current, name);
    return true;
  };
  if constexpr (std::same_as<T, Path>) {
    components(path, add);
  } else if (!normalized(current, path, add)) {
    throw std::invalid_argument("Expected a path inside the tree");
  }
  return current;
}

std::optional<Path> Path::find(const Path& parent, PathName name) {
  Interner& table = interner();
  const std::shared_lock lock(table.m_mutex);
  return table.find(parent, name);
}

std::optional<Path> Path::Interner::lookup(PathName path, bool partial) {
  if (has_root(path)) {
    return std::nullopt;
  }
  // Release a partial result only after unlocking on a miss.
  Path current;
  const std::shared_lock lock(m_mutex);
  const bool found = normalized(current, path, [&](PathName name) {
    std::optional<Path> next = find(current, name);
    if (!next) {
      return false;
    }
    current = std::move(*next);
    return true;
  });
  return found || partial ? std::optional(std::move(current)) : std::nullopt;
}

std::optional<Path> Path::find(PathName path) {
  return interner().lookup(path, false);
}

Path Path::longest_prefix(PathName path) {
  return interner().lookup(path, true).value_or(Path{});
}

std::size_t Path::component_count() {
  Interner& table = interner();
  const std::shared_lock lock(table.m_mutex);
  return table.m_segments.size();
}

}  // namespace makebelieve

std::strong_ordering makebelieve::Path::operator<=>(
    const Path& other) const noexcept {
  const std::uint32_t common = std::min(depth(), other.depth());
  const Segment* left = at_depth(common);
  const Segment* right = other.at_depth(common);
  if (left == right) {
    return depth() <=> other.depth();
  }
  while (left->parent != right->parent) {
    left = left->parent;
    right = right->parent;
  }
  return left->filename() <=> right->filename();
}

std::format_context::iterator std::formatter<makebelieve::Path, char>::format(
    const makebelieve::Path& path,
    std::format_context& ctx) const {
  auto out = ctx.out();
  auto write = [&](makebelieve::PathName name) {
#ifdef _WIN32
    // One UTF-16 code unit needs at most three bytes on average. Keep
    // surrogate pairs together when a component spans multiple chunks.
    constexpr int chunk = 128;
    char bytes[3 * chunk];
    while (!name.empty()) {
      auto count = std::min<std::size_t>(name.size(), chunk);
      if (count < name.size() && name[count - 1] >= 0xd800 &&
          name[count - 1] <= 0xdbff) {
        --count;
      }
      const int size = WideCharToMultiByte(
          CP_UTF8, WC_ERR_INVALID_CHARS, name.data(), static_cast<int>(count),
          bytes, sizeof(bytes), nullptr, nullptr);
      if (!size) {
        throw std::format_error("Invalid UTF-16 path component");
      }
      out = std::copy_n(bytes, size, out);
      name.remove_prefix(count);
    }
#else
    out = std::ranges::copy(name, out).out;
#endif
  };
  if (mode == 'f' || path.depth() <= 1) {
    write(path.filename());
    return out;
  }

  const char separator =
      mode == 'n' ? static_cast<char>(makebelieve::k_path_separator) : '/';
  bool first = true;
  makebelieve::components(path, [&](makebelieve::PathName name) {
    if (!first) {
      *out++ = separator;
    }
    first = false;
    write(name);
    return true;
  });
  return out;
}
