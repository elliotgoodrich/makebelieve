// SPDX-License-Identifier: MIT
#include "pathmap.hpp"

#include <gtest/gtest.h>

#include <format>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

namespace makebelieve {
namespace {

using Paths = std::vector<std::string>;

PathMap<int> map_of(const Paths& keys) {
  PathMap<int> map;
  for (const std::string& key : keys) {
    map[key] = 0;
  }
  return map;
}

Paths keys(const auto& range) {
  Paths out;
  for (const auto& [key, value] : range) {
    out.push_back(std::format("{}", key));
  }
  return out;
}

Paths children(const PathMap<int>& map, const Path& path) {
  return keys(map.children(path));
}

static_assert(std::ranges::forward_range<
              decltype(std::declval<PathMap<int>&>().ancestors(Path{}))>);
static_assert(std::ranges::forward_range<
              decltype(std::declval<PathMap<int>&>().children(Path{}))>);

// Siblings whose names extend or sort around "a/b" stay out of its subtree,
// however they compare as strings.
const Paths k_tree = {"",      "a",    "a/b", "a/b/c", "a/b/d/e",
                      "a/b-x", "a/bc", "a/c", "b"};

TEST(PathMapTest, ASubtreeIsThePathAndEverythingBeneathIt) {
  const PathMap<int> map = map_of(k_tree);
  EXPECT_EQ(keys(map.subtree("a/b")), (Paths{"a/b", "a/b/c", "a/b/d/e"}));
  EXPECT_EQ(keys(map.subtree("a/b/d")), (Paths{"a/b/d/e"}));
  EXPECT_EQ(keys(map.subtree(Path{})), keys(map));
  EXPECT_TRUE(map.subtree("a/z").empty());
}

TEST(PathMapTest, ErasingASubtreeLeavesTheRest) {
  PathMap<int> map = map_of(k_tree);
  EXPECT_EQ(map.erase_subtree("a/b"), 3U);
  EXPECT_EQ(keys(map), (Paths{"", "a", "a/b-x", "a/bc", "a/c", "b"}));
  EXPECT_EQ(map.erase_subtree("a/b"), 0U);
}

TEST(PathMapTest, ChildrenAreTheKeysOneElementDown) {
  const PathMap<int> map = map_of(k_tree);
  EXPECT_EQ(children(map, Path{}), (Paths{"a", "b"}));
  EXPECT_EQ(children(map, "a"), (Paths{"a/b", "a/b-x", "a/bc", "a/c"}));
  // "a/b/d" has no entry of its own, so is not a child; "a/b/d/e" is deeper.
  EXPECT_EQ(children(map, "a/b"), (Paths{"a/b/c"}));
  EXPECT_EQ(children(map, "a/b/d"), (Paths{"a/b/d/e"}));
  EXPECT_TRUE(children(map, "b").empty());
}

TEST(PathMapTest, AncestorsAreThePathAndEachEntryAboveItNearestFirst) {
  const PathMap<int> map = map_of(k_tree);
  EXPECT_EQ(keys(map.ancestors("a/b/c")), (Paths{"a/b/c", "a/b", "a", ""}));
  // Paths with no entry are passed over, the path itself included.
  EXPECT_EQ(keys(map.ancestors("a/b/d/e/f")),
            (Paths{"a/b/d/e", "a/b", "a", ""}));
  EXPECT_EQ(keys(map.ancestors(Path{})), (Paths{""}));
  EXPECT_TRUE(map_of({"a/b"}).ancestors("a/c").empty());
}

TEST(PathMapTest, CopiesAreIndependentValues) {
  PathMap<int> original{{"a", 1}, {"a/b", 2}};
  const PathMap<int> copy = original;
  EXPECT_EQ(copy, original);

  original["a/b"] = 3;
  EXPECT_NE(copy, original);
  EXPECT_EQ(copy.find("a/b")->second, 2);
}

}  // namespace
}  // namespace makebelieve
