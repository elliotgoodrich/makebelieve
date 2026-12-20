// SPDX-License-Identifier: MIT
#include "realdirectorytree.hpp"

#include "directorytreeutil.hpp"
#include "inmemorydirectorytree.hpp"
#include "iocontext.hpp"
#include "testsupport.hpp"
#include "testsupportutil.hpp"

#include <gtest/gtest.h>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <variant>
#include <vector>

namespace {
using makebelieve::Path;

// What every tree here watches for changes through.
makebelieve::IoContext& io() {
  static makebelieve::IoContext context;
  return context;
}

void write_file(const std::filesystem::path& path, std::string_view contents) {
  std::ofstream out(path, std::ios::binary);
  out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  out.close();
  ASSERT_TRUE(out) << "could not write " << path.string();
}

// Named for the type under test so TEST_F reads as RealDirectoryTree.<case>.
// That takes the name, so the class under test is spelled makebelieve::
// throughout this file.
class RealDirectoryTree : public ::testing::Test {
 protected:
  void SetUp() override {
    makebelieve::TestSupportUtil::write_sample(root());
    m_tree.emplace(root(), io());
  }

  const makebelieve::RealDirectoryTree& tree() const { return *m_tree; }
  const std::filesystem::path& root() const { return m_root.path(); }

 private:
  makebelieve::TemporaryDirectory m_root;
  // Neither copyable nor movable, so it is emplaced once the tree is on disk.
  std::optional<makebelieve::RealDirectoryTree> m_tree;
};

// Cross-checks the fixture's on-disk tree against a hand-built
// InMemoryDirectoryTree holding the same content via DirectoryTreeUtil.
// This is the primary check that every entry in the fixture has the right
// kind, size and content, at every path DirectoryTreeUtil actually walks
// (i.e. the canonical spelling ls() itself returns). The parameterized
// suites in directorytree.t.cpp exist for what a whole-tree diff can't
// exercise: unusual path spellings that still resolve to the same entry, and
// error handling.
TEST_F(RealDirectoryTree, MatchesAnEquivalentInMemoryDirectoryTree) {
  makebelieve::InMemoryDirectoryTree expected;
  makebelieve::TestSupportUtil::write_sample(expected);

  const std::string diff =
      makebelieve::DirectoryTreeUtil::diff(tree(), expected);
  EXPECT_TRUE(diff.empty()) << diff;
}

TEST_F(RealDirectoryTree, MTimeMatchesTheFileSystem) {
  // Both alternatives carry an mtime, and the Windows backend fills them from
  // different structs, so one file and one directory cover both branches.
  for (const std::string_view relative : {"hello.txt", "sub"}) {
    const std::expected<makebelieve::EntryInfo, std::error_code> result =
        tree().status_sync(relative);
    ASSERT_TRUE(result.has_value())
        << relative << ": " << result.error().message();

    const std::chrono::file_clock::time_point reported =
        std::visit([](const auto& info) { return info.mtime; }, *result);
    std::error_code error;
    const std::filesystem::file_time_type on_disk =
        std::filesystem::last_write_time(root() / relative, error);
    ASSERT_FALSE(error) << error.message();

    EXPECT_LT(std::chrono::abs(reported - on_disk), std::chrono::seconds(2))
        << relative;
  }
}

TEST_F(RealDirectoryTree, LsAgreesWithStatusForEveryChild) {
  const std::expected<std::vector<makebelieve::TreeEntry>, std::error_code>
      listing = tree().ls_sync("");
  ASSERT_TRUE(listing.has_value()) << listing.error().message();
  ASSERT_EQ(listing->size(), 4u);

  for (const makebelieve::TreeEntry& entry : *listing) {
    const std::expected<makebelieve::EntryInfo, std::error_code> direct =
        tree().status_sync(entry.path);
    ASSERT_TRUE(direct.has_value())
        << std::format("{}", entry.path) << ": " << direct.error().message();
    ASSERT_EQ(entry.info.index(), direct->index())
        << std::format("{}", entry.path);

    if (const auto* file = std::get_if<makebelieve::FileInfo>(&entry.info)) {
      EXPECT_EQ(file->size, std::get<makebelieve::FileInfo>(*direct).size)
          << std::format("{}", entry.path);
    }
  }
}

std::string read_range(
    const std::shared_ptr<const makebelieve::OpenedFile>& file,
    makebelieve::Offset offset,
    std::size_t size) {
  const std::expected<std::string, std::error_code> result =
      makebelieve::DirectoryTreeUtil::wait_read(file->read(offset, size));
  EXPECT_TRUE(result.has_value());
  return result.value_or(std::string{});
}

// A file taken whole is what status() and read() say it is.
TEST_F(RealDirectoryTree, OpenMatchesStatusAndRead) {
  for (const char* const path :
       {"hello.txt", "empty.txt", "binary.bin", "sub/nested.txt"}) {
    SCOPED_TRACE(path);
    const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                        std::error_code>
        whole = makebelieve::DirectoryTreeUtil::open(tree(), path);
    const std::expected<makebelieve::EntryInfo, std::error_code> status =
        tree().status_sync(path);
    const std::expected<std::string, std::error_code> read =
        makebelieve::DirectoryTreeUtil::read(tree(), path, 0, 1U << 20U);
    ASSERT_TRUE(whole.has_value()) << whole.error().message();
    ASSERT_TRUE(status.has_value());
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read_range(*whole, 0, read->size()), *read);
    const auto& file = std::get<makebelieve::FileInfo>(*status);
    EXPECT_EQ((*whole)->stat().value().size, file.size);
    EXPECT_EQ((*whole)->stat().value().mtime, file.mtime);
  }
}

TEST_F(RealDirectoryTree, OpenHandleObservesInPlaceWrites) {
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      opened = makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt");
  ASSERT_TRUE(opened.has_value());
  ASSERT_EQ(read_range(*opened, 0, 5), "hello");
  write_file(root() / "hello.txt", "new");
  EXPECT_EQ(read_range(*opened, 0, 5), "new");
  EXPECT_EQ((*opened)->stat().value().size, 3U);
  EXPECT_TRUE(read_range(*opened, 5, 1).empty());
  EXPECT_TRUE(read_range(*opened, 0, 0).empty());
}

TEST_F(RealDirectoryTree, OpenHandleFollowsFileAcrossRename) {
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      opened = makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt");
  ASSERT_TRUE(opened.has_value());
  write_file(root() / "replacement", "new");
  std::filesystem::rename(root() / "hello.txt", root() / "previous");
  std::filesystem::rename(root() / "replacement", root() / "hello.txt");
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      fresh = makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt");
  ASSERT_TRUE(fresh.has_value());
  EXPECT_EQ(read_range(*fresh, 0, 8), "new");
  EXPECT_EQ(read_range(*opened, 5, 6), " world");
  EXPECT_EQ((*opened)->stat().value().size, 11U);
  // Editing the renamed original changes what the retained handle sees.
  write_file(root() / "previous", "edited");
  EXPECT_EQ(read_range(*opened, 0, 8), "edited");
  EXPECT_EQ(read_range(*fresh, 0, 8), "new");
}

#ifndef _WIN32
TEST_F(RealDirectoryTree, AtomicReplacementKeepsTheOpenedInode) {
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      original = makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt");
  ASSERT_TRUE(original.has_value());
  write_file(root() / "next", "next version");
  std::filesystem::rename(root() / "next", root() / "hello.txt");
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      current = makebelieve::DirectoryTreeUtil::open(tree(), "hello.txt");
  ASSERT_TRUE(current.has_value());
  EXPECT_EQ(read_range(*original, 5, 6), " world");
  EXPECT_EQ(read_range(*current, 0, 4), "next");
}
#endif

TEST_F(RealDirectoryTree, OpenReadsASmallRangeOfALargeFile) {
  std::string large(3U << 20U, '\0');
  for (std::size_t i = 0; i < large.size(); ++i) {
    large[i] = static_cast<char>('a' + ((i * 7 + (i >> 13)) % 26));
  }
  write_file(root() / "large.bin", large);
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      whole = makebelieve::DirectoryTreeUtil::open(tree(), "large.bin");
  ASSERT_TRUE(whole.has_value()) << whole.error().message();
  // Two readers share the same native handle without sharing a file position.
  std::future<std::string> middle =
      std::async(std::launch::async, read_range, *whole, 2U << 20U, 17);
  EXPECT_EQ(read_range(*whole, 9, 23), large.substr(9, 23));
  EXPECT_EQ(middle.get(), large.substr(2U << 20U, 17));
  EXPECT_EQ((*whole)->stat().value().size, large.size());
}

TEST_F(RealDirectoryTree, OpenFailsAsReadDoes) {
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree(), "missing.txt").error(),
            std::errc::no_such_file_or_directory);
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree(), "missing/nested.txt")
                .error(),
            std::errc::no_such_file_or_directory);
  EXPECT_THROW((void)makebelieve::DirectoryTreeUtil::open(tree(), ".."),
               std::invalid_argument);
  // A directory can be listed but cannot be opened as a file.
  const std::expected<std::shared_ptr<const makebelieve::OpenedFile>,
                      std::error_code>
      directory = makebelieve::DirectoryTreeUtil::open(tree(), "sub");
  ASSERT_FALSE(directory.has_value());
  EXPECT_EQ(directory.error(), std::errc::is_a_directory);
}

// Collects the diffs a tree reports, for a test to wait on.
class ChangeLog {
  std::mutex m_mutex;
  std::condition_variable m_changed;
  std::vector<makebelieve::DirectoryTreeDiff> m_diffs;

 public:
  [[nodiscard]] std::function<void(const makebelieve::DirectoryTreeDiff&)>
  callback() {
    return [this](const makebelieve::DirectoryTreeDiff& diff) {
      {
        const std::lock_guard lock(m_mutex);
        m_diffs.push_back(diff);
      }
      m_changed.notify_all();
    };
  }

  // Waits (bounded) until some diff satisfies @a matches.
  template <class Predicate>
  [[nodiscard]] bool wait_for(Predicate matches) {
    std::unique_lock lock(m_mutex);
    return m_changed.wait_for(lock, std::chrono::seconds(10), [&] {
      return std::ranges::any_of(m_diffs, matches);
    });
  }

  // Whether some diff reported so far satisfies @a matches.
  template <class Predicate>
  [[nodiscard]] bool has(Predicate matches) {
    const std::lock_guard lock(m_mutex);
    return std::ranges::any_of(m_diffs, matches);
  }

  // Waits (bounded) until a diff names @a path itself, in any of its sets.
  [[nodiscard]] bool wait_for_entry(const Path& path) {
    return wait_for([&](const makebelieve::DirectoryTreeDiff& diff) {
      return diff.everything_dirty || diff.changed_paths.contains(path) ||
             diff.changed_listings.contains(path) ||
             diff.changed_subtrees.contains(path);
    });
  }

  // Waits (bounded) until a diff names @a path as a file written.
  [[nodiscard]] bool wait_for_write(const Path& path) {
    return wait_for([&](const makebelieve::DirectoryTreeDiff& diff) {
      return diff.everything_dirty || diff.changed_paths.contains(path);
    });
  }

  // Waits (bounded) until a diff names @a path as having come or gone.
  [[nodiscard]] bool wait_for_subtree(const Path& path) {
    return wait_for([&](const makebelieve::DirectoryTreeDiff& diff) {
      return diff.everything_dirty || diff.changed_subtrees.contains(path);
    });
  }

  // Waits (bounded) until a diff names @a directory's entries as changed.
  [[nodiscard]] bool wait_for_child_list(const Path& directory) {
    return wait_for([&](const makebelieve::DirectoryTreeDiff& diff) {
      return diff.everything_dirty || diff.changed_listings.contains(directory);
    });
  }
};

// Made the moment the subscription is in place, with no retry: the watch has
// to be armed before subscribe_to_changes returns.
TEST_F(RealDirectoryTree, ReportsAChangeMadeRightAfterSubscribing) {
  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  write_file(root() / "hello.txt", "changed");
  EXPECT_TRUE(log.wait_for_entry("hello.txt"));
}

TEST_F(RealDirectoryTree, ReportsChangesInSubdirectories) {
  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  write_file(root() / "sub" / "deeper" / "new.txt", "new");
  EXPECT_TRUE(log.wait_for_entry("sub/deeper/new.txt"));
  EXPECT_TRUE(log.wait_for_child_list("sub/deeper"));
}

TEST_F(RealDirectoryTree, ReportsAddedAndRemovedFilesInTheirParentsChildList) {
  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  write_file(root() / "added.txt", "added");
  EXPECT_TRUE(log.wait_for_subtree("added.txt"));
  EXPECT_TRUE(log.wait_for_child_list(""));

  std::filesystem::remove(root() / "sub" / "nested.txt");
  EXPECT_TRUE(log.wait_for_subtree("sub/nested.txt"));
  EXPECT_TRUE(log.wait_for_child_list("sub"));
}

// A file whose modification time alone moves - `touch`, say - has changed.
TEST_F(RealDirectoryTree, ReportsAFileWhoseModificationTimeAloneChanged) {
  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  const std::filesystem::path file = root() / "sub" / "nested.txt";
  std::filesystem::last_write_time(
      file, std::filesystem::last_write_time(file) + std::chrono::hours(1));
  EXPECT_TRUE(log.wait_for_write("sub/nested.txt"));
}

TEST_F(RealDirectoryTree, ReportsAFileCreatedAndDeleted) {
  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  const Path relative = "sub/deeper/brief.txt";
  write_file(root() / relative.native(), "brief");
  EXPECT_TRUE(log.wait_for_subtree(relative));

  ChangeLog after;
  const makebelieve::Subscription second =
      tree().subscribe_to_changes(after.callback());
  std::filesystem::remove(root() / relative.native());
  EXPECT_TRUE(after.wait_for_subtree(relative));
  EXPECT_TRUE(after.wait_for_child_list(relative.parent()));
}

// A directory's value is its entries, so its own modification time moving is
// no change.
TEST_F(RealDirectoryTree,
       DoesNotReportADirectoryWhoseModificationTimeAloneMoved) {
  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  const std::filesystem::path directory = root() / "sub";
  std::filesystem::last_write_time(
      directory,
      std::filesystem::last_write_time(directory) + std::chrono::hours(1));
  write_file(root() / "hello.txt", "after");
  // Whatever the directory's change was going to say has been said by the
  // time a file written after it is.
  ASSERT_TRUE(log.wait_for_entry("hello.txt"));
  EXPECT_FALSE(log.has([](const makebelieve::DirectoryTreeDiff& diff) {
    return diff.changes("sub");
  }));
}

// A directory an entry is added to is named as its entries changing, but
// never as though it came or went, or as a file written.
TEST_F(RealDirectoryTree, ReportsADirectoryAnEntryIsAddedToAsEntriesChanged) {
  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  write_file(root() / "sub" / "added.txt", "added");
  ASSERT_TRUE(log.wait_for_entry("sub/added.txt"));
  EXPECT_TRUE(log.wait_for_child_list("sub"));
  EXPECT_FALSE(log.has([](const makebelieve::DirectoryTreeDiff& diff) {
    return diff.changed_paths.contains("sub") ||
           diff.changed_subtrees.contains("sub");
  }));
}

// A directory moved in whole is named as a subtree, which stands for all it
// brought with it, however much that is.
TEST_F(RealDirectoryTree, ReportsADirectoryMovedInAsASubtree) {
  const makebelieve::TemporaryDirectory staging;
  const std::filesystem::path outside = staging.path() / "arriving";
  ASSERT_TRUE(std::filesystem::create_directories(outside / "inner"));
  write_file(outside / "inner" / "deep.txt", "deep");
  write_file(outside / "top.txt", "top");

  ChangeLog log;
  const makebelieve::Subscription subscription =
      tree().subscribe_to_changes(log.callback());
  // A rename only stays within one volume, which the temp directory is.
  std::filesystem::rename(outside, root() / "sub" / "arrived");
  const Path arrived = "sub/arrived";
  EXPECT_TRUE(log.wait_for_subtree(arrived));
  EXPECT_TRUE(log.wait_for_child_list("sub"));

  // And what lands in it afterwards is seen as usual: it is watched.
  write_file(root() / arrived.native() / "inner" / "later.txt", "later");
  EXPECT_TRUE(log.wait_for_entry(arrived / "inner" / "later.txt"));
}

// Every subscriber hears of a change, and one that has gone hears of no more.
TEST_F(RealDirectoryTree, NotifiesEverySubscriberUntilItUnsubscribes) {
  ChangeLog first;
  ChangeLog second;
  const makebelieve::Subscription kept =
      tree().subscribe_to_changes(first.callback());
  std::optional<makebelieve::Subscription> dropped =
      tree().subscribe_to_changes(second.callback());

  write_file(root() / "hello.txt", "one");
  EXPECT_TRUE(first.wait_for_entry("hello.txt"));
  EXPECT_TRUE(second.wait_for_entry("hello.txt"));

  dropped.reset();
  write_file(root() / "empty.txt", "two");
  EXPECT_TRUE(first.wait_for_entry("empty.txt"));
  // Both would have heard of it in the same pass, so the first having heard
  // is enough to know the second never will.
  EXPECT_FALSE(second.has([](const makebelieve::DirectoryTreeDiff& diff) {
    return diff.changes("empty.txt");
  }));
}

class RealDirectoryTreeWithAMissingRoot : public ::testing::Test {
 protected:
  const std::filesystem::path& root() const { return m_root; }

 private:
  makebelieve::TemporaryDirectory m_parent;
  std::filesystem::path m_root = m_parent.path() / "never_created";
};

TEST_F(RealDirectoryTreeWithAMissingRoot, ConstructionSucceeds) {
  // weakly_canonical must not throw on a path that is not there, so a
  // misconfigured root surfaces when it is queried rather than at startup.
  EXPECT_NO_THROW({ const makebelieve::RealDirectoryTree tree(root(), io()); });
}

TEST_F(RealDirectoryTreeWithAMissingRoot, EveryOperationFails) {
  const makebelieve::RealDirectoryTree tree(root(), io());

  const std::expected<makebelieve::EntryInfo, std::error_code> status =
      tree.status_sync("");
  ASSERT_FALSE(status.has_value());
  EXPECT_EQ(status.error(), std::errc::no_such_file_or_directory);

  const std::expected<std::vector<makebelieve::TreeEntry>, std::error_code>
      listing = tree.ls_sync("");
  ASSERT_FALSE(listing.has_value());
  EXPECT_EQ(listing.error(), std::errc::no_such_file_or_directory);

  const std::expected<std::string, std::error_code> read =
      makebelieve::DirectoryTreeUtil::read(tree, "anything.txt", 0, 8);
  ASSERT_FALSE(read.has_value());
  EXPECT_EQ(read.error(), std::errc::no_such_file_or_directory);
}

}  // namespace
