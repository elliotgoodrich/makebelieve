// SPDX-License-Identifier: MIT
#include "dependencyindex.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

namespace makebelieve {
namespace {

// The outputs that read @a path, in path order.
std::vector<Path> readers(const DependencyIndex& index, const Path& path) {
  std::vector<Path> out;
  index.add_readers(out, path, false);
  std::ranges::sort(out);
  return out;
}

// As above, but only those that listed it.
std::vector<Path> listers(const DependencyIndex& index, const Path& path) {
  std::vector<Path> out;
  index.add_readers(out, path, true);
  std::ranges::sort(out);
  return out;
}

std::vector<Path> subtree_readers(const DependencyIndex& index,
                                  const Path& path) {
  std::vector<Path> out;
  index.add_subtree_readers(out, path);
  std::ranges::sort(out);
  return out;
}

TEST(DependencyIndexTest, ReplacingInputsForgetsThoseBefore) {
  DependencyIndex index;
  index.replace("x", {"a", "b"});
  index.replace("y", {"a"});
  EXPECT_EQ(readers(index, "a"), (std::vector<Path>{"x", "y"}));

  index.replace("x", {"b", "c"});
  EXPECT_EQ(readers(index, "a"), (std::vector<Path>{"y"}));
  EXPECT_EQ(readers(index, "b"), (std::vector<Path>{"x"}));
  EXPECT_EQ(readers(index, "c"), (std::vector<Path>{"x"}));

  index.replace("x", {});
  EXPECT_EQ(subtree_readers(index, Path{}), (std::vector<Path>{"y"}));
}

TEST(DependencyIndexTest, ARemovedOutputReadsNothing) {
  DependencyIndex index;
  index.replace("x", {"a", {"dir", true}});
  index.replace("y", {"a"});

  index.remove("x");
  EXPECT_EQ(readers(index, "a"), (std::vector<Path>{"y"}));
  EXPECT_EQ(readers(index, "dir"), std::vector<Path>{});
  EXPECT_EQ(subtree_readers(index, Path{}), (std::vector<Path>{"y"}));

  index.remove("x");  // nothing left to forget
  index.replace("x", {"b"});
  EXPECT_EQ(readers(index, "a"), (std::vector<Path>{"y"}));
  EXPECT_EQ(readers(index, "b"), (std::vector<Path>{"x"}));
}

TEST(DependencyIndexTest, TellsWhichReadersListedAnInput) {
  DependencyIndex index;
  index.replace("lists", {{"dir", true}});
  index.replace("looks", {"dir"});
  EXPECT_EQ(readers(index, "dir"), (std::vector<Path>{"lists", "looks"}));
  EXPECT_EQ(listers(index, "dir"), (std::vector<Path>{"lists"}));

  index.replace("lists", {"dir"});
  EXPECT_EQ(readers(index, "dir"), (std::vector<Path>{"lists", "looks"}));
  EXPECT_EQ(listers(index, "dir"), std::vector<Path>{});
}

TEST(DependencyIndexTest, AnInputNamedTwiceIsListedIfEitherIs) {
  DependencyIndex index;
  index.replace("first", {{"dir", true}, {"dir", false}});
  index.replace("last", {{"dir", false}, {"dir", true}});
  EXPECT_EQ(readers(index, "dir"), (std::vector<Path>{"first", "last"}));
  EXPECT_EQ(listers(index, "dir"), (std::vector<Path>{"first", "last"}));

  index.remove("first");
  index.remove("last");
  EXPECT_EQ(readers(index, "dir"), std::vector<Path>{});
}

TEST(DependencyIndexTest, ASubtreeIsThePathAndEverythingBeneathIt) {
  DependencyIndex index;
  index.replace("at", {"dir"});
  index.replace("beneath", {"dir/sub/file"});
  index.replace("beside", {"dir-x", "dirs/file"});
  index.replace("above", {{Path{}, true}});
  EXPECT_EQ(subtree_readers(index, "dir"),
            (std::vector<Path>{"at", "beneath"}));
  EXPECT_EQ(subtree_readers(index, "dir/sub"), (std::vector<Path>{"beneath"}));
  EXPECT_EQ(subtree_readers(index, "dir/other"), std::vector<Path>{});
}

// Windows ignores case, so two spellings there are one input.
TEST(DependencyIndexTest, MatchesInputsAsTheFilesystemWould) {
  DependencyIndex index;
  index.replace("x", {{"Dir/File", false}, {"dir/file", true}});
#ifdef _WIN32
  EXPECT_EQ(listers(index, "DIR/FILE"), (std::vector<Path>{"x"}));
  EXPECT_EQ(subtree_readers(index, "DIR"), (std::vector<Path>{"x"}));
#else
  EXPECT_EQ(readers(index, "DIR/FILE"), std::vector<Path>{});
  EXPECT_EQ(listers(index, "Dir/File"), std::vector<Path>{});
  EXPECT_EQ(listers(index, "dir/file"), (std::vector<Path>{"x"}));
#endif
  index.remove("x");
  EXPECT_EQ(subtree_readers(index, Path{}), std::vector<Path>{});
}

}  // namespace
}  // namespace makebelieve
