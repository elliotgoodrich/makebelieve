// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <iterator>
#include <map>
#include <ranges>
#include <utility>

namespace makebelieve {

/// @class PathMap
/// A sorted map from paths to @a T that also answers where its keys lie in a
/// directory hierarchy: what is beneath a path, and what lies directly in it.
/// A value type, copied and compared as its entries are.
///
/// Keys are relative and lexically normal, the empty path naming the root,
/// beneath which every other key lies. Paths compare element by element, so a
/// path and everything beneath it are adjacent, and found in logarithmic time.
template <class T>
class PathMap {
  // A path standing for everything at or beneath it, against which the keys
  // of that subtree compare equivalent, and every other key as a path does.
  // Ordering is unaffected, since a subtree's keys are adjacent.
  struct Subtree {
    const std::filesystem::path& root;
  };

  struct Less {
    using is_transparent = void;

    [[nodiscard]] bool operator()(const std::filesystem::path& a,
                                  const std::filesystem::path& b) const {
      return a < b;
    }

    // Whatever is beneath the root compares no less than it, so only what
    // comes before the root comes before its subtree.
    [[nodiscard]] bool operator()(const std::filesystem::path& key,
                                  Subtree subtree) const {
      return key < subtree.root;
    }

    [[nodiscard]] bool operator()(Subtree subtree,
                                  const std::filesystem::path& key) const {
      return subtree.root < key && !is_at_or_beneath(key, subtree.root);
    }
  };

  using Map = std::map<std::filesystem::path, T, Less>;
  Map m_map;

  [[nodiscard]] static bool is_at_or_beneath(
      const std::filesystem::path& path,
      const std::filesystem::path& ancestor) {
    return std::ranges::mismatch(ancestor, path).in1 == ancestor.end();
  }

 public:
  using key_type = std::filesystem::path;
  using mapped_type = T;
  using value_type = typename Map::value_type;
  using iterator = typename Map::iterator;
  using const_iterator = typename Map::const_iterator;

  PathMap() = default;
  PathMap(std::initializer_list<value_type> entries) : m_map(entries) {}

  [[nodiscard]] iterator begin() { return m_map.begin(); }
  [[nodiscard]] const_iterator begin() const { return m_map.begin(); }
  [[nodiscard]] iterator end() { return m_map.end(); }
  [[nodiscard]] const_iterator end() const { return m_map.end(); }

  [[nodiscard]] std::size_t size() const { return m_map.size(); }
  [[nodiscard]] bool empty() const { return m_map.empty(); }

  [[nodiscard]] iterator find(const std::filesystem::path& path) {
    return m_map.find(path);
  }
  [[nodiscard]] const_iterator find(const std::filesystem::path& path) const {
    return m_map.find(path);
  }
  [[nodiscard]] bool contains(const std::filesystem::path& path) const {
    return m_map.contains(path);
  }

  T& operator[](const std::filesystem::path& path) { return m_map[path]; }

  template <class Value>
    requires std::assignable_from<T&, Value&&> &&
             std::constructible_from<T, Value&&>
  std::pair<iterator, bool> insert_or_assign(const std::filesystem::path& path,
                                             Value&& value) {
    return m_map.insert_or_assign(path, std::forward<Value>(value));
  }

  std::size_t erase(const std::filesystem::path& path) {
    return m_map.erase(path);
  }
  iterator erase(const_iterator position) { return m_map.erase(position); }

  /// The entry for @a path, if there is one, followed by every entry beneath
  /// it, in order.
  [[nodiscard]] std::ranges::subrange<iterator> subtree(
      const std::filesystem::path& path) {
    const auto [first, last] = m_map.equal_range(Subtree{path});
    return {first, last};
  }
  [[nodiscard]] std::ranges::subrange<const_iterator> subtree(
      const std::filesystem::path& path) const {
    const auto [first, last] = m_map.equal_range(Subtree{path});
    return {first, last};
  }

  /// Erases the entries subtree() gives for @a path, returning how many.
  std::size_t erase_subtree(const std::filesystem::path& path) {
    const auto [first, last] = m_map.equal_range(Subtree{path});
    const auto erased = static_cast<std::size_t>(std::distance(first, last));
    m_map.erase(first, last);
    return erased;
  }

  /// Iterates the entries children() gives, jumping over whatever lies
  /// beneath each rather than visiting it.
  class ChildIterator {
    const Map* m_map = nullptr;
    const_iterator m_it;
    const_iterator m_last;
    // How many elements the parent has; a child has one more.
    std::size_t m_depth = 0;

    friend class PathMap;

    ChildIterator(const Map& map,
                  const_iterator it,
                  const_iterator last,
                  std::size_t depth)
        : m_map(&map), m_it(it), m_last(last), m_depth(depth) {
      settle();
    }

    // Moves on from an entry deeper than a child to the first entry after
    // the subtree of the child it lies beneath - a directory with no entry
    // of its own - until it reaches a child or the end.
    void settle() {
      while (m_it != m_last) {
        const std::filesystem::path& key = m_it->first;
        if (static_cast<std::size_t>(std::distance(key.begin(), key.end())) ==
            m_depth + 1) {
          return;
        }
        std::filesystem::path child;
        auto element = key.begin();
        for (std::size_t i = 0; i <= m_depth; ++i, ++element) {
          child /= *element;
        }
        m_it = m_map->upper_bound(Subtree{child});
      }
    }

   public:
    using value_type = typename Map::value_type;
    using difference_type = std::ptrdiff_t;

    ChildIterator() = default;

    [[nodiscard]] const value_type& operator*() const { return *m_it; }
    [[nodiscard]] const value_type* operator->() const { return &*m_it; }

    ChildIterator& operator++() {
      m_it = m_map->upper_bound(Subtree{m_it->first});
      settle();
      return *this;
    }

    ChildIterator operator++(int) {
      ChildIterator previous = *this;
      ++*this;
      return previous;
    }

    [[nodiscard]] friend bool operator==(const ChildIterator& a,
                                         const ChildIterator& b) {
      return a.m_it == b.m_it;
    }
  };

  /// Each entry one element beneath @a path, in order. Skips what lies
  /// deeper, so iterating it costs a lookup for each entry directly in
  /// @a path, and for each directory directly in it with no entry of its own.
  [[nodiscard]] std::ranges::subrange<ChildIterator> children(
      const std::filesystem::path& path) const {
    auto [first, last] = m_map.equal_range(Subtree{path});
    if (first != last && first->first == path) {
      ++first;
    }
    const auto depth =
        static_cast<std::size_t>(std::distance(path.begin(), path.end()));
    return {ChildIterator(m_map, first, last, depth),
            ChildIterator(m_map, last, last, depth)};
  }

  /// Iterates the entries ancestors() gives, looking up each path on the way
  /// to the root in turn.
  class AncestorIterator {
    const Map* m_map = nullptr;
    // The path looked up last, which m_it holds the entry of - unless the
    // root's lookup found nothing, which ends the range.
    std::filesystem::path m_probe;
    const_iterator m_it;

    friend class PathMap;

    AncestorIterator(const Map& map, std::filesystem::path path)
        : m_map(&map), m_probe(std::move(path)), m_it(map.find(m_probe)) {
      settle();
    }

    // Moves up from a path with no entry to the nearest that has one.
    void settle() {
      while (m_it == m_map->end() && !m_probe.empty()) {
        m_probe = m_probe.parent_path();
        m_it = m_map->find(m_probe);
      }
    }

   public:
    using value_type = typename Map::value_type;
    using difference_type = std::ptrdiff_t;

    AncestorIterator() = default;

    [[nodiscard]] const value_type& operator*() const { return *m_it; }
    [[nodiscard]] const value_type* operator->() const { return &*m_it; }

    AncestorIterator& operator++() {
      if (m_probe.empty()) {
        m_it = m_map->end();
      } else {
        m_probe = m_probe.parent_path();
        m_it = m_map->find(m_probe);
        settle();
      }
      return *this;
    }

    AncestorIterator operator++(int) {
      AncestorIterator previous = *this;
      ++*this;
      return previous;
    }

    [[nodiscard]] friend bool operator==(const AncestorIterator& a,
                                         const AncestorIterator& b) {
      return a.m_it == b.m_it;
    }

    [[nodiscard]] friend bool operator==(const AncestorIterator& it,
                                         std::default_sentinel_t) {
      return it.m_it == it.m_map->end();
    }
  };

  /// The entry for @a path, if there is one, followed by the entry for each
  /// directory on the way from it to the root that has one, nearest first.
  [[nodiscard]] std::ranges::subrange<AncestorIterator, std::default_sentinel_t>
  ancestors(std::filesystem::path path) const {
    return {AncestorIterator(m_map, std::move(path)), std::default_sentinel};
  }

  [[nodiscard]] friend bool operator==(const PathMap&,
                                       const PathMap&) = default;
};

}  // namespace makebelieve
