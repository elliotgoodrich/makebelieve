// SPDX-License-Identifier: MIT
#include "path.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <ranges>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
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
bool components(Path path, Visit visit) {
  // Walk parent links once, then emit the components in forward order.
  std::array<Path, 32> local;
  std::vector<Path> deep;
  const std::uint32_t depth = path.depth();
  Path* parts = local.data();
  if (depth > local.size()) {
    deep.resize(depth);
    parts = deep.data();
  }
  for (std::uint32_t i = depth; i > 0; --i) {
    parts[i - 1] = path;
    path = path.parent();
  }
  for (std::uint32_t i = 0; i < depth; ++i) {
    if (!visit(parts[i].filename())) {
      return false;
    }
  }
  return true;
}

Path at_depth(Path path, std::uint32_t depth) {
  while (path.depth() > depth) {
    path = path.parent();
  }
  return path;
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
  std::shared_mutex m_mutex;
  std::pmr::monotonic_buffer_resource m_storage;
  std::vector<Path> m_slots;
  std::size_t m_count = 0;

  static std::size_t slot(const std::vector<Path>& slots,
                          Path parent,
                          PathName name);
  Path insert(Path parent, PathName name);
  template <class T>
  Path append(Path current, T path);
  std::optional<Path> lookup(PathName path, bool partial);
};

Path::Interner& Path::interner() {
  static Interner table;
  return table;
}

std::optional<Path> Path::parse(std::string_view text) {
  try {
    return Path(text);
  } catch (const std::invalid_argument&) {
    return std::nullopt;
  }
}

Path Path::append(Path path) const {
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

bool Path::is_within(Path ancestor) const noexcept {
  return at_depth(*this, ancestor.depth()) == ancestor;
}

Path Path::relative_to(Path ancestor) const {
  if (ancestor.empty()) {
    return *this;
  }
  if (!is_within(ancestor)) {
    throw std::invalid_argument("Expected a path beneath the ancestor");
  }
  std::vector<PathName> names;
  names.reserve(depth() - ancestor.depth());
  for (Path at = *this; at != ancestor; at = at.parent()) {
    names.push_back(at.filename());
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
  for (Path p = *this; !p.empty(); p = p.parent()) {
    length += p.filename().size();
  }
  out->resize_and_overwrite(
      length, [this, length, child](PathChar* data, std::size_t) {
        PathChar* end = data + length;
        if (!child.empty()) {
          end = std::ranges::copy_backward(child, end).out;
          *--end = k_path_separator;
        }
        for (Path p = *this; !p.empty(); p = p.parent()) {
          end = std::ranges::copy_backward(p.filename(), end).out;
          if (!p.parent().empty()) {
            *--end = k_path_separator;
          }
        }
        return length;
      });
}

std::size_t Path::Interner::slot(const std::vector<Path>& slots,
                                 Path parent,
                                 PathName name) {
  const auto mask = slots.size() - 1;
  const auto hash = std::hash<Path>{}(parent);
  auto i = (std::hash<PathName>{}(name) ^ (hash + (hash >> 5))) & mask;
  while (!slots[i].empty() &&
         (slots[i].parent() != parent || slots[i].filename() != name)) {
    i = (i + 1) & mask;
  }
  return i;
}

Path Path::Interner::insert(Path parent, PathName name) {
  if (!m_slots.empty()) {
    const Path existing = m_slots[slot(m_slots, parent, name)];
    if (!existing.empty()) {
      return existing;
    }
  }
  if (m_count * 3 >= m_slots.size() * 2) {
    std::vector<Path> grown(m_slots.empty() ? 16 : m_slots.size() * 2);
    for (const Path path : m_slots) {
      if (!path.empty()) {
        grown[slot(grown, path.parent(), path.filename())] = path;
      }
    }
    m_slots.swap(grown);
  }
  using Segment = Path::Segment;
  static_assert(sizeof(void*) != 8 || sizeof(Segment) == 16);
  if (name.size() > std::numeric_limits<std::uint16_t>::max() ||
      name.size() >
          (std::numeric_limits<std::size_t>::max() - sizeof(Segment)) /
              sizeof(PathChar) ||
      parent.depth() == std::numeric_limits<std::uint16_t>::max()) {
    throw std::length_error("Path exceeds segment limits");
  }
  const auto bytes = name.size() * sizeof(PathChar);
  auto* storage = m_storage.allocate(sizeof(Segment) + bytes, alignof(Segment));
  auto* segment =
      std::construct_at(static_cast<Segment*>(storage), parent.m_segment,
                        static_cast<std::uint16_t>(name.size()),
                        static_cast<std::uint16_t>(parent.depth() + 1));
  std::memcpy(segment + 1, name.data(), bytes);
  constexpr std::size_t k_component_warning_threshold = 1'000'000;
  if (++m_count == k_component_warning_threshold) {
    std::fprintf(stderr,
                 "makebelieve: warning: %zu unique path components interned. "
                 "Their storage is retained until process exit.\n",
                 m_count);
  }
  return m_slots[slot(m_slots, parent, name)] = Path(segment);
}

Path Path::intern(Path parent, PathName name) {
  check_component(name);
  Interner& table = interner();
  const std::unique_lock lock(table.m_mutex);
  return table.insert(parent, name);
}

template <class T>
Path Path::Interner::append(Path current, T path) {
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

std::optional<Path> Path::find(Path parent, PathName name) {
  Interner& table = interner();
  const std::shared_lock lock(table.m_mutex);
  if (!table.m_slots.empty()) {
    const Path path =
        table.m_slots[Interner::slot(table.m_slots, parent, name)];
    if (!path.empty()) {
      return path;
    }
  }
  return std::nullopt;
}

std::optional<Path> Path::Interner::lookup(PathName path, bool partial) {
  if (has_root(path)) {
    return std::nullopt;
  }
  const std::shared_lock lock(m_mutex);
  Path current;
  const bool found = normalized(current, path, [&](PathName name) {
    if (m_slots.empty()) {
      return false;
    }
    const Path next = m_slots[slot(m_slots, current, name)];
    if (next.empty()) {
      return false;
    }
    current = next;
    return true;
  });
  return found || partial ? std::optional(current) : std::nullopt;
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
  return table.m_count;
}

}  // namespace makebelieve

std::strong_ordering makebelieve::Path::operator<=>(Path other) const noexcept {
  const std::uint32_t common = std::min(depth(), other.depth());
  Path left = at_depth(*this, common);
  Path right = at_depth(other, common);
  if (left == right) {
    return depth() <=> other.depth();
  }
  while (left.parent() != right.parent()) {
    left = left.parent();
    right = right.parent();
  }
  return left.filename() <=> right.filename();
}

std::format_context::iterator std::formatter<makebelieve::Path, char>::format(
    makebelieve::Path path,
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
