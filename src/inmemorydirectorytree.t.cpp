// SPDX-License-Identifier: MIT
#include "inmemorydirectorytree.hpp"

#include "directorytreeutil.hpp"

#include <gtest/gtest.h>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <variant>
#include <vector>

namespace {
using makebelieve::Path;

void expect_file(const makebelieve::EntryInfo& info,
                 std::size_t expected_size) {
  ASSERT_TRUE(std::holds_alternative<makebelieve::FileInfo>(info))
      << "expected a file, got a directory";
  EXPECT_EQ(std::get<makebelieve::FileInfo>(info).size, expected_size);
}

void expect_directory(const makebelieve::EntryInfo& info) {
  EXPECT_TRUE(std::holds_alternative<makebelieve::DirectoryInfo>(info))
      << "expected a directory, got a file";
}

// ls() order is unspecified, so every listing assertion goes through here
// rather than indexing the raw vector.
std::vector<std::string> sorted_names(
    const std::vector<makebelieve::TreeEntry>& entries) {
  std::vector<std::string> names;
  names.reserve(entries.size());
  for (const makebelieve::TreeEntry& entry : entries) {
    names.push_back(
        std::format("{}", entry.path.relative_to(entry.path.parent())));
  }
  std::sort(names.begin(), names.end());
  return names;
}

// What @a diff names, in path order, as `<set> <path>`: the root as `.`.
std::vector<std::string> described(const makebelieve::DirectoryTreeDiff& diff) {
  std::map<Path, std::string> named;
  for (const makebelieve::Path& path : diff.changed_paths) {
    named[path] = "path";
  }
  for (const makebelieve::Path& path : diff.changed_listings) {
    named[path] = "listing";
  }
  for (const makebelieve::Path& path : diff.changed_subtrees) {
    named[path] = "subtree";
  }
  std::vector<std::string> lines;
  for (const auto& [path, set] : named) {
    lines.push_back(
        set + " " +
        (path.empty() ? std::string(".") : std::format("{}", path)));
  }
  return lines;
}

// Named for the type under test so TEST_F reads as InMemoryDirectoryTree.
// That takes the name, so the class under test is spelled makebelieve::
// throughout this file.
class InMemoryDirectoryTree : public ::testing::Test {
 protected:
  void SetUp() override {
    m_tree.write_file("hello.txt", "hello world");
    m_tree.write_file("empty.txt", "");
    m_tree.write_file("binary.bin",
                      std::string{'\r', '\n', '\0', static_cast<char>(0xff)});
    m_tree.make_directory("sub");
    m_tree.write_file("sub/nested.txt", "nested");
    m_tree.make_directory("sub/deeper");
  }

  makebelieve::InMemoryDirectoryTree& tree() { return m_tree; }

 private:
  makebelieve::InMemoryDirectoryTree m_tree;
};

// ---------------------------------------------------------------------------
// Invalid external names must be rejected before the tree is consulted.
struct EscapeCase {
  std::string_view label;
  std::filesystem::path input;
};

class EscapingPath : public InMemoryDirectoryTree,
                     public ::testing::WithParamInterface<EscapeCase> {};

TEST_P(EscapingPath, IsRejectedBeforeTreeAccess) {
  const EscapeCase& c = GetParam();

  EXPECT_THROW((void)tree().status_sync(c.input.native()),
               std::invalid_argument);
  EXPECT_THROW((void)tree().ls_sync(c.input.native()), std::invalid_argument);
  EXPECT_THROW((void)makebelieve::DirectoryTreeUtil::read(
                   tree(), c.input.native(), -1, 8),
               std::invalid_argument);
  EXPECT_THROW((void)makebelieve::DirectoryTreeUtil::read(
                   tree(), c.input.native(), 0, 0),
               std::invalid_argument);
}

INSTANTIATE_TEST_SUITE_P(
    InMemoryDirectoryTree,
    EscapingPath,
    ::testing::Values(EscapeCase{"parent", ".."},
                      EscapeCase{"parent_file", "../outside.txt"},
                      EscapeCase{"through_a_directory",
                                 "sub/../../outside.txt"},
                      EscapeCase{"interior_segments_collapse", "sub/../.."},
                      EscapeCase{"root_directory", "/absolute.txt"}),
    [](const ::testing::TestParamInfo<EscapeCase>& info) {
      return std::string(info.param.label);
    });

// ---------------------------------------------------------------------------
// status()
// ---------------------------------------------------------------------------

enum class Kind { File, Directory, Error };

struct StatusCase {
  std::string_view label;
  Path input;
  Kind expected;
  std::size_t size;
};

class StatusEntry : public InMemoryDirectoryTree,
                    public ::testing::WithParamInterface<StatusCase> {};

TEST_P(StatusEntry, MatchesExpectation) {
  const StatusCase& c = GetParam();
  const std::expected<makebelieve::EntryInfo, std::error_code> result =
      tree().status_sync(c.input);

  if (c.expected == Kind::Error) {
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::errc::no_such_file_or_directory);
    return;
  }

  ASSERT_TRUE(result.has_value()) << result.error().message();
  if (c.expected == Kind::Directory) {
    expect_directory(*result);
  } else {
    expect_file(*result, c.size);
  }
}

INSTANTIATE_TEST_SUITE_P(
    InMemoryDirectoryTree,
    StatusEntry,
    ::testing::Values(
        StatusCase{"empty_is_the_root", "", Kind::Directory, 0},
        StatusCase{"dot_is_the_root", ".", Kind::Directory, 0},
        StatusCase{"up_from_a_directory", "sub/..", Kind::Directory, 0},
        StatusCase{"up_from_a_missing_directory", "missing/..", Kind::Directory,
                   0},
        StatusCase{"file", "hello.txt", Kind::File, 11},
        StatusCase{"empty_file", "empty.txt", Kind::File, 0},
        StatusCase{"binary_file", "binary.bin", Kind::File, 4},
        StatusCase{"directory", "sub", Kind::Directory, 0},
        StatusCase{"nested_directory", "sub/deeper", Kind::Directory, 0},
        StatusCase{"nested_file", "sub/nested.txt", Kind::File, 6},
        StatusCase{"leading_dot", "./hello.txt", Kind::File, 11},
        StatusCase{"round_trip", "sub/../hello.txt", Kind::File, 11},
        // Accepted even though `missing` does not exist - the guard is
        // purely lexical and never consults m_entries.
        StatusCase{"round_trip_through_nothing", "missing/../hello.txt",
                   Kind::File, 11},
        StatusCase{"missing", "missing.txt", Kind::Error, 0},
        StatusCase{"missing_under_a_directory", "sub/missing.txt", Kind::Error,
                   0}),
    [](const ::testing::TestParamInfo<StatusCase>& info) {
      return std::string(info.param.label);
    });

// ---------------------------------------------------------------------------
// ls()
// ---------------------------------------------------------------------------

struct LsCase {
  std::string_view label;
  Path input;
  // nullopt means the call is expected to fail.
  std::optional<std::vector<std::string>> expected;
};

class LsListing : public InMemoryDirectoryTree,
                  public ::testing::WithParamInterface<LsCase> {};

TEST_P(LsListing, MatchesExpectation) {
  const LsCase& c = GetParam();
  const std::expected<std::vector<makebelieve::TreeEntry>, std::error_code>
      result = tree().ls_sync(c.input);

  if (!c.expected.has_value()) {
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), std::errc::no_such_file_or_directory);
    return;
  }

  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(sorted_names(*result), *c.expected);
}

INSTANTIATE_TEST_SUITE_P(
    InMemoryDirectoryTree,
    LsListing,
    ::testing::Values(LsCase{"root", "",
                             std::vector<std::string>{"binary.bin", "empty.txt",
                                                      "hello.txt", "sub"}},
                      LsCase{"dot", ".",
                             std::vector<std::string>{"binary.bin", "empty.txt",
                                                      "hello.txt", "sub"}},
                      LsCase{"subdirectory", "sub",
                             std::vector<std::string>{"deeper", "nested.txt"}},
                      LsCase{"round_trip_through_nothing", "missing/../sub",
                             std::vector<std::string>{"deeper", "nested.txt"}},
                      // An existing but empty directory succeeds with no
                      // entries, which must stay distinguishable from an error.
                      LsCase{"empty_directory", "sub/deeper",
                             std::vector<std::string>{}},
                      LsCase{"file", "hello.txt", std::nullopt},
                      LsCase{"nested_file", "sub/nested.txt", std::nullopt},
                      LsCase{"missing", "missing", std::nullopt}),
    [](const ::testing::TestParamInfo<LsCase>& info) {
      return std::string(info.param.label);
    });

// ---------------------------------------------------------------------------
// read()
// ---------------------------------------------------------------------------

struct ReadCase {
  std::string_view label;
  Path input;
  makebelieve::Offset offset;
  std::size_t size;
  std::string expected;
};

class ReadSlice : public InMemoryDirectoryTree,
                  public ::testing::WithParamInterface<ReadCase> {};

TEST_P(ReadSlice, ReturnsExpectedBytes) {
  const ReadCase& c = GetParam();
  const std::expected<std::string, std::error_code> result =
      makebelieve::DirectoryTreeUtil::read(tree(), c.input, c.offset, c.size);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(*result, c.expected);
}

INSTANTIATE_TEST_SUITE_P(
    InMemoryDirectoryTree,
    ReadSlice,
    ::testing::Values(
        ReadCase{"whole_file", "hello.txt", 0, 11, "hello world"},
        ReadCase{"prefix", "hello.txt", 0, 5, "hello"},
        ReadCase{"offset", "hello.txt", 6, 5, "world"},
        ReadCase{"over_read", "hello.txt", 0, 64, "hello world"},
        ReadCase{"offset_and_over_read", "hello.txt", 6, 64, "world"},
        ReadCase{"offset_at_end", "hello.txt", 11, 8, ""},
        ReadCase{"offset_past_end", "hello.txt", 64, 8, ""},
        ReadCase{"zero_size", "hello.txt", 3, 0, ""},
        ReadCase{"empty_file", "empty.txt", 0, 8, ""},
        ReadCase{"binary", "binary.bin", 0, 4,
                 std::string{'\r', '\n', '\0', static_cast<char>(0xff)}},
        ReadCase{"binary_offset", "binary.bin", 2, 2,
                 std::string{'\0', static_cast<char>(0xff)}},
        ReadCase{"nested", "sub/nested.txt", 0, 6, "nested"},
        ReadCase{"round_trip_through_nothing", "missing/../hello.txt", 0, 5,
                 "hello"},
        // A zero-size read succeeds even against a missing file, per the
        // interface contract: it returns before the entry is looked up.
        ReadCase{"zero_size_of_a_missing_file", "missing.txt", 0, 0, ""}),
    [](const ::testing::TestParamInfo<ReadCase>& info) {
      return std::string(info.param.label);
    });

struct ReadFailureCase {
  std::string_view label;
  Path input;
  makebelieve::Offset offset;
  std::size_t size;
  std::errc expected;
};

class ReadFailure : public InMemoryDirectoryTree,
                    public ::testing::WithParamInterface<ReadFailureCase> {};

TEST_P(ReadFailure, FailsAsExpected) {
  const ReadFailureCase& c = GetParam();
  const std::expected<std::string, std::error_code> result =
      makebelieve::DirectoryTreeUtil::read(tree(), c.input, c.offset, c.size);

  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error(), c.expected);
}

INSTANTIATE_TEST_SUITE_P(
    InMemoryDirectoryTree,
    ReadFailure,
    ::testing::Values(
        ReadFailureCase{"missing", "missing.txt", 0, 8,
                        std::errc::no_such_file_or_directory},
        ReadFailureCase{"missing_under_a_directory", "sub/missing.txt", 0, 8,
                        std::errc::no_such_file_or_directory},
        ReadFailureCase{"missing_interior_directory", "missing/nested.txt", 0,
                        8, std::errc::no_such_file_or_directory},
        ReadFailureCase{"negative_offset", "hello.txt", -1, 8,
                        std::errc::invalid_argument},
        ReadFailureCase{"negative_offset_of_a_missing_file", "missing.txt", -1,
                        8, std::errc::invalid_argument},
        ReadFailureCase{"negative_offset_and_zero_size", "hello.txt", -1, 0,
                        std::errc::invalid_argument},
        ReadFailureCase{"directory", "sub", 0, 8, std::errc::is_a_directory},
        ReadFailureCase{"root", "", 0, 8, std::errc::is_a_directory}),
    [](const ::testing::TestParamInfo<ReadFailureCase>& info) {
      return std::string(info.param.label);
    });

// ---------------------------------------------------------------------------
// Manipulators and the diffs they produce.

TEST_F(InMemoryDirectoryTree, MissingMountLookupDoesNotInternTheName) {
  const makebelieve::PathString missing =
      std::filesystem::path("unseen/mount-probe").native();
  ASSERT_FALSE(Path::find(missing));
  EXPECT_FALSE(tree().lookup({}, missing, {}));
  EXPECT_FALSE(Path::find(missing));
}

TEST(DirectoryTreeDiff, PathsRemainValidAfterSourceIsGone) {
  makebelieve::DirectoryTreeDiff saved;
  {
    makebelieve::InMemoryDirectoryTree tree;
    tree.make_directory("dir");
    const makebelieve::Subscription subscription = tree.subscribe_to_changes(
        [&](const makebelieve::DirectoryTreeDiff& diff) { saved = diff; });
    tree.make_directory("dir/child");
  }
  const makebelieve::Path child = "dir/child";
  EXPECT_TRUE(saved.changed_subtrees.contains(child));
  const Path unknown = child / "unknown";
  const Path other = "dir/other";
  const std::size_t before = Path::component_count();
  EXPECT_TRUE(saved.changes("dir"));
  EXPECT_TRUE(saved.changes(unknown));
  EXPECT_FALSE(saved.changes(other));
  EXPECT_EQ(makebelieve::Path::component_count(), before);
  makebelieve::DirectoryTreeDiff copy = saved;
  copy.changed_paths.insert(other);
  EXPECT_TRUE(copy.changes(other));
  EXPECT_FALSE(saved.changes(other));
}
// ---------------------------------------------------------------------------

// Subscribes for the fixture's lifetime and records every diff delivered, in
// order, so a test can assert on both the tree's new state and exactly what
// was reported about the change that produced it.
class InMemoryDirectoryTreeChanges : public InMemoryDirectoryTree {
 protected:
  void SetUp() override {
    InMemoryDirectoryTree::SetUp();
    m_subscription = tree().subscribe_to_changes(
        [this](const makebelieve::DirectoryTreeDiff& diff) {
          m_diffs.push_back(diff);
        });
  }

  const std::vector<makebelieve::DirectoryTreeDiff>& diffs() const {
    return m_diffs;
  }

 private:
  std::vector<makebelieve::DirectoryTreeDiff> m_diffs;
  std::optional<makebelieve::Subscription> m_subscription;
};

TEST_F(InMemoryDirectoryTreeChanges, WriteFileCreatesANewFile) {
  tree().write_file("new.txt", "content");

  const std::expected<makebelieve::EntryInfo, std::error_code> status =
      tree().status_sync("new.txt");
  ASSERT_TRUE(status.has_value());
  expect_file(*status, 7);
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::read(tree(), "new.txt", 0, 7),
            "content");

  ASSERT_EQ(diffs().size(), 1u);
  EXPECT_FALSE(diffs()[0].everything_dirty);
  EXPECT_EQ(described(diffs()[0]),
            (std::vector<std::string>{"listing .", "subtree new.txt"}));
}

TEST_F(InMemoryDirectoryTreeChanges, WriteFileOverwritesAnExistingFile) {
  tree().write_file("hello.txt", "goodbye");

  EXPECT_EQ(makebelieve::DirectoryTreeUtil::read(tree(), "hello.txt", 0, 7),
            "goodbye");

  // The parent's entries did not change - only the file's own content.
  ASSERT_EQ(diffs().size(), 1u);
  EXPECT_EQ(described(diffs()[0]), std::vector<std::string>{"path hello.txt"});
}

TEST_F(InMemoryDirectoryTreeChanges, MakeDirectoryAddsAnEmptyDirectory) {
  tree().make_directory("sub/new_dir");

  const std::expected<std::vector<makebelieve::TreeEntry>, std::error_code>
      listing = tree().ls_sync("sub/new_dir");
  ASSERT_TRUE(listing.has_value());
  EXPECT_TRUE(listing->empty());

  ASSERT_EQ(diffs().size(), 1u);
  EXPECT_EQ(described(diffs()[0]),
            (std::vector<std::string>{"listing sub", "subtree sub/new_dir"}));
}

TEST_F(InMemoryDirectoryTreeChanges, RemoveDeletesAFile) {
  tree().remove("hello.txt");

  EXPECT_EQ(tree().status_sync("hello.txt").error(),
            std::errc::no_such_file_or_directory);

  ASSERT_EQ(diffs().size(), 1u);
  EXPECT_EQ(described(diffs()[0]),
            (std::vector<std::string>{"listing .", "subtree hello.txt"}));
}

TEST_F(InMemoryDirectoryTreeChanges, RemoveDeletesADirectoryAndItsContents) {
  tree().remove("sub");

  EXPECT_EQ(tree().status_sync("sub").error(),
            std::errc::no_such_file_or_directory);
  EXPECT_EQ(tree().status_sync("sub/nested.txt").error(),
            std::errc::no_such_file_or_directory);
  EXPECT_EQ(tree().status_sync("sub/deeper").error(),
            std::errc::no_such_file_or_directory);

  ASSERT_EQ(diffs().size(), 1u);
  EXPECT_EQ(described(diffs()[0]),
            (std::vector<std::string>{"listing .", "subtree sub",
                                      "subtree sub/deeper",
                                      "subtree sub/nested.txt"}));
}

TEST_F(InMemoryDirectoryTree, LiveEntriesSurviveLargeSnapshotReplacement) {
  const Path old = "old";
  for (int pass = 0; pass < 2; ++pass) {
    tree().make_directory(old);
    for (int i = 0; i < 1500; ++i) {
      tree().write_file(old / std::to_string(i), "x");
    }
    tree().remove(old);
    ASSERT_TRUE(tree().status_sync("sub/nested.txt").has_value());
    tree().write_file("sub/added", "ok");
    tree().remove("sub/added");
    EXPECT_EQ(tree().ls_sync("sub").value().size(), 2U);
  }
}

TEST_F(InMemoryDirectoryTree, ListingInternsNothing) {
  const std::size_t before = Path::component_count();
  const auto listing = tree().ls_sync("sub");
  ASSERT_TRUE(listing.has_value());
  ASSERT_FALSE(listing->empty());
  EXPECT_EQ(Path::component_count(), before);
  for (const makebelieve::TreeEntry& entry : *listing) {
    EXPECT_EQ(entry.path.parent(), "sub");
    EXPECT_TRUE(tree().status_sync(entry.path).has_value());
  }
}

TEST_F(InMemoryDirectoryTree, OnlyADirectoryWithNothingInItIsEmpty) {
  makebelieve::InMemoryDirectoryTree fresh;
  fresh.make_directory("dir");
  EXPECT_TRUE(fresh.is_empty_directory("dir"));
  EXPECT_FALSE(fresh.is_empty_directory("missing"));

  fresh.write_file("dir/file.txt", "x");
  EXPECT_FALSE(fresh.is_empty_directory("dir"));
  EXPECT_FALSE(fresh.is_empty_directory("dir/file.txt"));

  fresh.remove("dir/file.txt");
  EXPECT_TRUE(fresh.is_empty_directory("dir"));
}

TEST_F(InMemoryDirectoryTree, ListingsTrackSubtreeRemovalAndRecreation) {
  tree().make_directory("sub/deeper/child");
  tree().write_file("sub/deeper/child/deep.txt", "deep");
  tree().write_file("sub/deeper.txt", "sibling");
  const Path unicode_name("caf\u00e9.txt");
  tree().write_file(Path("sub") / unicode_name, "unicode");

  tree().remove("sub/deeper");
  auto listing = tree().ls_sync("sub");
  ASSERT_TRUE(listing.has_value());
  ASSERT_EQ(listing->size(), 3U);
  EXPECT_TRUE(std::ranges::any_of(*listing, [&](const auto& entry) {
    return entry.path == Path("sub") / unicode_name;
  }));
  EXPECT_FALSE(tree().status_sync("sub/deeper/child/deep.txt").has_value());

  tree().remove(Path("sub") / unicode_name);
  tree().make_directory("sub/deeper");
  listing = tree().ls_sync("sub");
  ASSERT_TRUE(listing.has_value());
  EXPECT_EQ(sorted_names(*listing),
            (std::vector<std::string>{"deeper", "deeper.txt", "nested.txt"}));
  const auto recreated = tree().ls_sync("sub/deeper");
  ASSERT_TRUE(recreated.has_value());
  EXPECT_TRUE(recreated->empty());
}

TEST_F(InMemoryDirectoryTreeChanges, SetMtimeUpdatesOnlyTheMtime) {
  const auto original =
      std::get<makebelieve::FileInfo>(*tree().status_sync("hello.txt")).mtime;
  const auto updated = original + std::chrono::hours(1);

  tree().set_mtime("hello.txt", updated);

  const std::expected<makebelieve::EntryInfo, std::error_code> status =
      tree().status_sync("hello.txt");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(std::get<makebelieve::FileInfo>(*status).mtime, updated);
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::read(tree(), "hello.txt", 0, 11),
            "hello world");

  ASSERT_EQ(diffs().size(), 1u);
  EXPECT_EQ(described(diffs()[0]), std::vector<std::string>{"path hello.txt"});
}

// A directory's value is its entries, so its mtime moving alone - the root's
// included - changes nothing a diff reports.
TEST_F(InMemoryDirectoryTreeChanges, SetMtimeOfADirectoryIsNoChange) {
  const auto updated = std::chrono::file_clock::now() + std::chrono::hours(1);
  tree().set_mtime(Path{}, updated);
  tree().set_mtime("sub", updated);

  const std::expected<makebelieve::EntryInfo, std::error_code> status =
      tree().status_sync("");
  ASSERT_TRUE(status.has_value());
  EXPECT_EQ(std::get<makebelieve::DirectoryInfo>(*status).mtime, updated);

  EXPECT_TRUE(diffs().empty());
}

TEST_F(InMemoryDirectoryTreeChanges, EveryChangeIsReportedInOrder) {
  tree().write_file("a.txt", "1");
  tree().write_file("b.txt", "2");
  tree().remove("a.txt");

  ASSERT_EQ(diffs().size(), 3u);
  EXPECT_EQ(described(diffs()[0]),
            (std::vector<std::string>{"listing .", "subtree a.txt"}));
  EXPECT_EQ(described(diffs()[1]),
            (std::vector<std::string>{"listing .", "subtree b.txt"}));
  EXPECT_EQ(described(diffs()[2]),
            (std::vector<std::string>{"listing .", "subtree a.txt"}));
}

TEST_F(InMemoryDirectoryTree, MultipleSubscribersAreAllNotified) {
  int first_calls = 0;
  int second_calls = 0;
  const makebelieve::Subscription first =
      tree().subscribe_to_changes([&](const auto&) { ++first_calls; });
  const makebelieve::Subscription second =
      tree().subscribe_to_changes([&](const auto&) { ++second_calls; });

  tree().write_file("new.txt", "x");

  EXPECT_EQ(first_calls, 1);
  EXPECT_EQ(second_calls, 1);
}

TEST_F(InMemoryDirectoryTree, UnsubscribingStopsFurtherNotifications) {
  int calls = 0;
  {
    const makebelieve::Subscription subscription =
        tree().subscribe_to_changes([&](const auto&) { ++calls; });
    tree().write_file("new.txt", "x");
  }
  EXPECT_EQ(calls, 1);

  tree().write_file("another.txt", "y");
  EXPECT_EQ(calls, 1);
}

// ---------------------------------------------------------------------------
// Thread safety.
// ---------------------------------------------------------------------------

// A callback may read the tree: notifications fire with the write's lock
// released, so the re-entrant read takes a fresh shared lock instead of
// deadlocking, and sees the just-written value.
TEST_F(InMemoryDirectoryTree, ACallbackCanReadTheTreeDuringNotification) {
  std::optional<std::string> observed;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes([&](const auto&) {
        const std::expected<std::string, std::error_code> content =
            makebelieve::DirectoryTreeUtil::read(tree(), "reentrant.txt", 0,
                                                 64);
        if (content.has_value()) {
          observed = *content;
        }
      });

  tree().write_file("reentrant.txt", "written");

  ASSERT_TRUE(observed.has_value());
  EXPECT_EQ(*observed, "written");
}

// Many threads at once: each writer owns distinct files while readers race
// them. Every write must read back afterwards as its own name, with no data
// race.
TEST_F(InMemoryDirectoryTree, ConcurrentReadersAndWritersStayConsistent) {
  constexpr int k_writers = 8;
  constexpr int k_writes_per_thread = 100;

  const auto name_for = [](int writer, int index) {
    return "w" + std::to_string(writer) + "_" + std::to_string(index) + ".txt";
  };

  {
    std::vector<std::jthread> threads;
    threads.reserve(k_writers * 2);
    for (int w = 0; w < k_writers; ++w) {
      threads.emplace_back([this, w, &name_for] {
        for (int i = 0; i < k_writes_per_thread; ++i) {
          const std::string name = name_for(w, i);
          tree().write_file(name, name);
        }
      });
    }
    // Readers race the writers. List the growing root occasionally so
    // readers keep exercising both status and listing lookups.
    for (int r = 0; r < k_writers; ++r) {
      threads.emplace_back([this] {
        for (int i = 0; i < k_writes_per_thread; ++i) {
          (void)tree().status_sync("w0_0.txt");
          if (i % 20 == 0) {
            (void)tree().ls_sync("");
          }
        }
      });
    }
  }  // jthreads join here

  // Every write landed and reads back as itself.
  for (int w = 0; w < k_writers; ++w) {
    for (int i = 0; i < k_writes_per_thread; ++i) {
      const std::string name = name_for(w, i);
      const std::expected<std::string, std::error_code> content =
          makebelieve::DirectoryTreeUtil::read(tree(), name, 0, 64);
      ASSERT_TRUE(content.has_value()) << name;
      EXPECT_EQ(*content, name);
    }
  }
}

}  // namespace

// An open reads the bytes and metadata published together by write_file().
TEST_F(InMemoryDirectoryTree, OpenReturnsContentAndMetadata) {
  const std::chrono::file_clock::time_point mtime =
      std::chrono::file_clock::now();
  tree().write_file("whole.txt", "whole", mtime);
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      first = makebelieve::DirectoryTreeUtil::open(tree(), "whole.txt");
  ASSERT_TRUE(first.has_value()) << first.error().message();
  EXPECT_EQ(
      makebelieve::DirectoryTreeUtil::wait_read((*first)->read(0, 16)).value(),
      "whole");
  EXPECT_EQ((*first)->stat().value().size, 5U);
  EXPECT_EQ((*first)->stat().value().mtime, mtime);
}

TEST_F(InMemoryDirectoryTree, OpensShareAFileVersionUntilItsMetadataChanges) {
  const std::shared_ptr<const makebelieve::OpenedFile> first =
      makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt").value();
  const std::shared_ptr<const makebelieve::OpenedFile> again =
      makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt").value();
  EXPECT_EQ(first, again);
  const makebelieve::FileInfo before = first->stat().value();
  const std::chrono::file_clock::time_point updated =
      before.mtime + std::chrono::seconds(1);

  tree().set_mtime("hello.txt", updated);
  const std::shared_ptr<const makebelieve::OpenedFile> next =
      makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt").value();
  EXPECT_NE(next, first);
  EXPECT_EQ(first->stat().value().mtime, before.mtime);
  EXPECT_EQ(next->stat().value().mtime, updated);
  EXPECT_EQ(
      makebelieve::DirectoryTreeUtil::wait_read(next->read(0, before.size))
          .value(),
      "hello world");
}

// Writing a file replaces its content rather than changing it, so content
// already taken is left as it was.
TEST_F(InMemoryDirectoryTree, OpenContentOutlivesAWrite) {
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      before = makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt");
  tree().write_file("hello.txt", "goodbye");
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      after = makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt");
  ASSERT_TRUE(before.has_value());
  ASSERT_TRUE(after.has_value());
  EXPECT_EQ(
      makebelieve::DirectoryTreeUtil::wait_read((*before)->read(0, 16)).value(),
      "hello world");
  EXPECT_EQ(
      makebelieve::DirectoryTreeUtil::wait_read((*after)->read(0, 16)).value(),
      "goodbye");
  EXPECT_EQ((*after)->stat().value().size, 7U);
}

// An opened file standing for a built output's file on disk.
static std::shared_ptr<const makebelieve::OpenedFile> opened_content(
    std::string bytes) {
  return makebelieve::DirectoryTreeUtil::memory_file(
      std::make_shared<const std::string>(std::move(bytes)),
      std::chrono::file_clock::time_point());
}

static std::string read_all(const makebelieve::OpenedFile& file) {
  return makebelieve::DirectoryTreeUtil::wait_read(file.read(0, 1024)).value();
}

// A file given another opened file reads through it, but reports the size and
// mtime it was given without asking that file.
TEST_F(InMemoryDirectoryTree, AFileGivenContentReadsThroughItAsReported) {
  makebelieve::InMemoryDirectoryTree tree;
  const std::chrono::file_clock::time_point built =
      std::chrono::file_clock::time_point(std::chrono::hours(2));
  tree.write_file("out.txt", opened_content("shared bytes"),
                  makebelieve::FileInfo{.size = 12, .mtime = built});

  const std::shared_ptr<const makebelieve::OpenedFile> opened =
      makebelieve::DirectoryTreeUtil::open(tree, "out.txt").value();
  EXPECT_EQ(read_all(*opened), "shared bytes");
  EXPECT_EQ(
      makebelieve::DirectoryTreeUtil::wait_read(opened->read(7, 16)).value(),
      "bytes");
  EXPECT_EQ(opened->stat().value().size, 12U);
  EXPECT_EQ(opened->stat().value().mtime, built);
  const makebelieve::FileInfo info =
      std::get<makebelieve::FileInfo>(*tree.status_sync("out.txt"));
  EXPECT_EQ(info.size, 12U);
  EXPECT_EQ(info.mtime, built);
}

// Every open of one version shares it, and keeps its content however the
// file is replaced or removed.
TEST_F(InMemoryDirectoryTree, AnOpenPinsItsVersion) {
  makebelieve::InMemoryDirectoryTree tree;
  std::shared_ptr<const makebelieve::OpenedFile> source =
      opened_content("first");
  const std::weak_ptr<const makebelieve::OpenedFile> watch = source;
  tree.write_file(
      "out.txt", std::move(source),
      makebelieve::FileInfo{.size = 5,
                            .mtime = std::chrono::file_clock::time_point()});
  const std::shared_ptr<const makebelieve::OpenedFile> first =
      makebelieve::DirectoryTreeUtil::open(tree, "out.txt").value();
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree, "out.txt").value(),
            first);

  tree.write_file("out.txt", "second");
  EXPECT_EQ(
      read_all(*makebelieve::DirectoryTreeUtil::open(tree, "out.txt").value()),
      "second");
  tree.remove("out.txt");
  EXPECT_FALSE(watch.expired());
  EXPECT_EQ(read_all(*first), "first");
}

TEST_F(InMemoryDirectoryTree, OpenFailsAsReadDoes) {
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree(), "missing.txt").error(),
            std::errc::no_such_file_or_directory);
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree(), "sub").error(),
            std::errc::is_a_directory);
  EXPECT_THROW(
      (void)makebelieve::DirectoryTreeUtil::open(tree(), "../escape.txt"),
      std::invalid_argument);
}
