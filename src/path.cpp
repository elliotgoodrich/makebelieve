// SPDX-License-Identifier: MIT
#include "path.hpp"

#include "filesystemutil.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

namespace makebelieve {
namespace {

#ifdef _WIN32
constexpr PathName k_separators = L"\\/";
#else
constexpr PathName k_separators = "/";
#endif

// Iterating filesystem::path constructs owning component paths on MSVC.
// Split its native view directly, preserving the final empty component.
template <class Visit>
bool components(PathName text, Visit visit) {
  if (text.empty()) {
    return true;
  }
  for (;;) {
    const auto end = text.find_first_of(k_separators);
    if (end == PathName::npos) {
      return visit(text);
    }
    if (!visit(text.substr(0, end))) {
      return false;
    }
    const auto next = text.find_first_not_of(k_separators, end);
    if (next == PathName::npos) {
      return visit(PathName{});
    }
    text.remove_prefix(next);
  }
}

Path at_depth(Path path, std::uint32_t depth) {
  while (path.depth() > depth) {
    path = path.parent();
  }
  return path;
}

void check_component(PathName name) {
  if (name.empty() || name.find_first_of(k_separators) != PathName::npos) {
    throw std::invalid_argument("Expected one path component");
  }
}

}  // namespace

PathPool::PathPool(ScopedPath parent, PathName name)
    : m_parent_pool(parent.m_pool) {
  check_component(name);
  const std::unique_lock lock(m_parent_pool->m_mutex);
  m_parent_pool->check_parent(parent);
  const auto& slots = m_parent_pool->m_slots;
  if (!slots.empty() && !slots[slot(slots, parent, name)].empty()) {
    throw std::invalid_argument("Path already interned under this parent");
  }
  m_parent_pool->check_available(parent, name);
  m_root = insert(parent, name);
  m_parent_pool->m_subtrees.push_back(m_root);
}

PathPool::~PathPool() {
  if (m_parent_pool) {
    const std::unique_lock lock(m_parent_pool->m_mutex);
    std::erase(m_parent_pool->m_subtrees, m_root);
  }
}

void PathPool::check_available(Path parent, PathName name) const {
  for (const Path root : m_subtrees) {
    if (root.parent() == parent && root.filename() == name) {
      throw std::invalid_argument("Path reserved by a child pool");
    }
  }
}

ScopedPath PathPool::root() & {
  return {m_root, *this};
}

ScopedPath PathPool::operator/(PathName name) & {
  return root() / name;
}

ScopedPath ScopedPath::operator/(PathName name) const {
  return {m_pool->intern(*this, name), *m_pool};
}

#ifdef _WIN32
PathPool::PathPool(ScopedPath parent, std::string_view utf8)
    : PathPool(parent, FileSystemUtil::path_from_utf8(utf8).native()) {}

ScopedPath PathPool::operator/(std::string_view utf8) & {
  return root() / utf8;
}

ScopedPath ScopedPath::operator/(std::string_view utf8) const {
  return *this / FileSystemUtil::path_from_utf8(utf8).native();
}
#endif

bool Path::is_within(Path ancestor) const noexcept {
  return at_depth(*this, ancestor.depth()) == ancestor;
}

std::filesystem::path Path::native(PathName child) const {
  if (empty()) {
    return child.empty() ? std::filesystem::path{}
                         : std::filesystem::path(child);
  }
  std::size_t length = depth() - 1;
  if (!child.empty()) {
    length += 1 + child.size();
  }
  for (Path p = *this; !p.empty(); p = p.parent()) {
    length += p.filename().size();
  }
  std::filesystem::path::string_type result;
  result.resize_and_overwrite(
      length, [this, length, child](PathChar* out, std::size_t) {
        auto* end = out + length;
        if (!child.empty()) {
          end = std::ranges::copy_backward(child, end).out;
          *--end = std::filesystem::path::preferred_separator;
        }
        for (Path p = *this; !p.empty(); p = p.parent()) {
          end = std::ranges::copy_backward(p.filename(), end).out;
          if (!p.parent().empty()) {
            *--end = std::filesystem::path::preferred_separator;
          }
        }
        return length;
      });
  return {std::move(result)};
}

std::size_t PathPool::slot(const std::vector<Path>& slots,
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

Path PathPool::insert(Path parent, PathName name) {
  if (!m_slots.empty()) {
    const Path existing = m_slots[slot(m_slots, parent, name)];
    if (!existing.empty()) {
      return existing;
    }
  }
  if (!m_subtrees.empty()) {
    check_available(parent, name);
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
  if (bytes != 0) {
    std::memcpy(segment + 1, name.data(), bytes);
  }
  ++m_count;
  return m_slots[slot(m_slots, parent, name)] = Path(segment);
}

void PathPool::check_parent(Path parent) const {
  if (parent != m_root &&
      (parent.empty() || m_slots.empty() ||
       m_slots[slot(m_slots, parent.parent(), parent.filename())] != parent)) {
    throw std::invalid_argument("Parent belongs to another path pool");
  }
}

Path PathPool::intern(Path parent, PathName name) {
  check_component(name);
  const std::unique_lock lock(m_mutex);
  if (parent.empty()) {
    parent = m_root;
  }
  check_parent(parent);
  return insert(parent, name);
}

Path PathPool::intern(const std::filesystem::path& path) {
  if (path.has_root_path()) {
    throw std::invalid_argument("Expected a tree-relative path");
  }
  const std::unique_lock lock(m_mutex);
  Path current = m_root;
  components(path.native(), [&](PathName name) {
    current = insert(current, name);
    return true;
  });
  return current;
}

std::optional<Path> PathPool::find(Path parent, PathName name) const {
  const std::shared_lock lock(m_mutex);
  if (parent.empty()) {
    parent = m_root;
  }
  if (!m_slots.empty()) {
    const Path path = m_slots[slot(m_slots, parent, name)];
    // The root is indexed under a borrowed parent outside this pool.
    if (!path.empty() && path != m_root) {
      return path;
    }
  }
  return std::nullopt;
}

std::optional<Path> PathPool::lookup(const std::filesystem::path& path,
                                     bool partial) const {
  if (path.has_root_path()) {
    return std::nullopt;
  }
  const std::shared_lock lock(m_mutex);
  Path current = m_root;
  const bool found = components(path.native(), [&](PathName name) {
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

std::optional<Path> PathPool::find(const std::filesystem::path& path) const {
  return lookup(path, false);
}

Path PathPool::longest_prefix(const std::filesystem::path& path) const {
  return lookup(path, true).value_or(Path{});
}

std::size_t PathPool::size() const {
  const std::shared_lock lock(m_mutex);
  return m_count;
}

}  // namespace makebelieve

bool std::less<makebelieve::Path>::operator()(
    makebelieve::Path a,
    makebelieve::Path b) const noexcept {
  const auto depth = std::min(a.depth(), b.depth());
  auto left = makebelieve::at_depth(a, depth);
  auto right = makebelieve::at_depth(b, depth);
  if (left == right) {
    return a.depth() < b.depth();
  }
  while (left.parent() != right.parent()) {
    left = left.parent();
    right = right.parent();
  }
  const int order = left.filename().compare(right.filename());
  // Identical sibling names in separate pools still have distinct identities.
  return order != 0 ? order < 0
                    : std::less<const void*>{}(left.m_segment, right.m_segment);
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

  // Walk parent links once, then emit the components in forward order.
  std::array<makebelieve::Path, 32> local;
  std::vector<makebelieve::Path> deep;
  const auto depth = path.depth();
  auto* parts = local.data();
  if (depth > local.size()) {
    deep.resize(depth);
    parts = deep.data();
  }
  for (auto i = depth; i > 0; --i) {
    parts[i - 1] = path;
    path = path.parent();
  }
  const char separator =
      mode == 'n'
          ? static_cast<char>(std::filesystem::path::preferred_separator)
          : '/';
  write(parts[0].filename());
  for (std::uint32_t i = 1; i < depth; ++i) {
    *out++ = separator;
    write(parts[i].filename());
  }
  return out;
}
