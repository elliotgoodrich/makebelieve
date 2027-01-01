// SPDX-License-Identifier: MIT
#include "realdirectorytree.hpp"

#include "directorytreeutil.hpp"
#include "inmemorydirectorytree.hpp"
#include "iocontext.hpp"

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
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace {
using makebelieve::Path;

// What every tree here watches for changes through.
makebelieve::IoContext& io() {
  static makebelieve::IoContext context;
  return context;
}

std::filesystem::path platform_absolute_path() {
#ifdef _WIN32
  return std::filesystem::path("C:\\Windows");
#else
  return std::filesystem::path("/etc");
#endif
}

// Binary content built byte by byte rather than from a literal: the embedded
// nul and the 0xff both need to survive, and 0xff is not portably a char.
std::string binary_contents() {
  return std::string{'\r', '\n', '\0', static_cast<char>(0xff)};
}

// Returns an empty path on failure so the caller can ASSERT - create_directory
// returning false means the name already existed, which is the collision we
// must not silently share with another run.
std::filesystem::path make_temp_directory() {
  std::random_device entropy;
  for (int attempt = 0; attempt < 5; ++attempt) {
    const std::filesystem::path candidate =
        std::filesystem::temp_directory_path() /
        ("makebelieve_rdt_" + std::to_string(entropy()) + "_" +
         std::to_string(entropy()));
    std::error_code error;
    if (std::filesystem::create_directory(candidate, error) && !error) {
      return candidate;
    }
  }
  return {};
}

void write_file(const std::filesystem::path& path, std::string_view contents) {
  std::ofstream out(path, std::ios::binary);
  out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  out.close();
  ASSERT_TRUE(out) << "could not write " << path.string();
}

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

// ls() order is unspecified on both platforms, so every listing assertion goes
// through here rather than indexing the raw vector.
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

// Named for the type under test so TEST_F reads as RealDirectoryTree.<case>.
// That takes the name, so the class under test is spelled makebelieve::
// throughout this file.
class RealDirectoryTree : public ::testing::Test {
 protected:
  void SetUp() override {
    m_root = make_temp_directory();
    ASSERT_FALSE(m_root.empty()) << "could not create a temp directory";

    write_file(m_root / "hello.txt", "hello world");
    write_file(m_root / "empty.txt", "");
    write_file(m_root / "binary.bin", binary_contents());
    ASSERT_TRUE(std::filesystem::create_directory(m_root / "sub"));
    write_file(m_root / "sub" / "nested.txt", "nested");
    ASSERT_TRUE(std::filesystem::create_directory(m_root / "sub" / "deeper"));

    m_tree.emplace(m_root, io());
  }

  void TearDown() override {
    m_tree.reset();
    std::error_code ignored;
    std::filesystem::remove_all(m_root, ignored);
  }

  const makebelieve::RealDirectoryTree& tree() const { return *m_tree; }
  const std::filesystem::path& root() const { return m_root; }

 private:
  std::filesystem::path m_root;
  // Neither copyable nor movable, so it is emplaced once the tree is on disk.
  std::optional<makebelieve::RealDirectoryTree> m_tree;
};

// Cross-checks the fixture's on-disk tree against a hand-built
// InMemoryDirectoryTree describing the same content via DirectoryTreeUtil.
// This is the primary check that every entry in the fixture has the right
// kind, size and content, at every path DirectoryTreeUtil actually walks
// (i.e. the canonical spelling ls() itself returns). The parameterized
// suites below exist for what a whole-tree diff can't exercise: unusual
// path spellings that still resolve to the same entry, and error handling.
TEST_F(RealDirectoryTree, MatchesAnEquivalentInMemoryDirectoryTree) {
  makebelieve::InMemoryDirectoryTree expected;
  expected.write_file("hello.txt", "hello world");
  expected.write_file("empty.txt", "");
  expected.write_file("binary.bin", binary_contents());
  expected.make_directory("sub");
  expected.write_file("sub/nested.txt", "nested");
  expected.make_directory("sub/deeper");

  const std::string diff =
      makebelieve::DirectoryTreeUtil::diff(tree(), expected);
  EXPECT_TRUE(diff.empty()) << diff;
}

// ---------------------------------------------------------------------------
// Invalid external names must be rejected before the tree is consulted.
struct EscapeCase {
  std::string_view label;
  std::filesystem::path input;
};

class EscapingPath : public RealDirectoryTree,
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
    RealDirectoryTree,
    EscapingPath,
    ::testing::Values(EscapeCase{"parent", ".."},
                      EscapeCase{"parent_file", "../outside.txt"},
                      EscapeCase{"through_a_real_directory",
                                 "sub/../../outside.txt"},
                      EscapeCase{"interior_segments_collapse", "sub/../.."},
                      EscapeCase{"root_directory", "/absolute.txt"},
                      EscapeCase{"absolute", platform_absolute_path()}),
    [](const ::testing::TestParamInfo<EscapeCase>& info) {
      return std::string(info.param.label);
    });

// ---------------------------------------------------------------------------
// status()
// ---------------------------------------------------------------------------

enum class Kind { File, Directory, Error };

// What the OS reports for a path that runs through a file as if it were a
// directory, and for listing a file.
#ifdef _WIN32
constexpr std::errc k_through_a_file = std::errc::no_such_file_or_directory;
// ERROR_DIRECTORY, which has no portable equivalent.
const std::error_condition k_listing_a_file(267, std::system_category());
#else
constexpr std::errc k_through_a_file = std::errc::not_a_directory;
const std::error_condition k_listing_a_file = std::errc::not_a_directory;
#endif

struct StatusCase {
  std::string_view label;
  Path input;
  Kind expected;
  std::size_t size;
  std::errc error = std::errc::no_such_file_or_directory;
};

class StatusEntry : public RealDirectoryTree,
                    public ::testing::WithParamInterface<StatusCase> {};

TEST_P(StatusEntry, MatchesExpectation) {
  const StatusCase& c = GetParam();
  const std::expected<makebelieve::EntryInfo, std::error_code> result =
      tree().status_sync(c.input);

  if (c.expected == Kind::Error) {
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), c.error) << result.error().message();
    return;
  }

  ASSERT_TRUE(result.has_value()) << result.error().message();
  if (c.expected == Kind::Directory) {
    expect_directory(*result);
  } else {
    expect_file(*result, c.size);
  }
}

// Content-matching coverage (kind and size for every entry actually in the
// fixture) lives in MatchesAnEquivalentInMemoryDirectoryTree above; these
// cases are for path spellings and error conditions a whole-tree diff never
// exercises, since it only ever looks up the canonical spelling ls() itself
// returns.
INSTANTIATE_TEST_SUITE_P(
    RealDirectoryTree,
    StatusEntry,
    ::testing::Values(
        StatusCase{"dot_is_the_root", ".", Kind::Directory, 0},
        StatusCase{"up_from_a_real_directory", "sub/..", Kind::Directory, 0},
        StatusCase{"up_from_a_missing_directory", "missing/..", Kind::Directory,
                   0},
        // Normalisation that lands back on a real file.
        StatusCase{"leading_dot", "./hello.txt", Kind::File, 11},
        StatusCase{"round_trip", "sub/../hello.txt", Kind::File, 11},
        // Accepted even though `missing` does not exist - the guard is purely
        // lexical and never consults the disk.
        StatusCase{"round_trip_through_nothing", "missing/../hello.txt",
                   Kind::File, 11},
        // A failure is reported as the OS gave it.
        StatusCase{"missing", "missing.txt", Kind::Error, 0},
        StatusCase{"missing_under_a_directory", "sub/missing.txt", Kind::Error,
                   0},
        StatusCase{"file_used_as_a_directory", "hello.txt/nested", Kind::Error,
                   0, k_through_a_file}),
    [](const ::testing::TestParamInfo<StatusCase>& info) {
      return std::string(info.param.label);
    });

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

// ---------------------------------------------------------------------------
// ls()
// ---------------------------------------------------------------------------

struct LsCase {
  std::string_view label;
  Path input;
  // nullopt means the call is expected to fail, with `error`.
  std::optional<std::vector<std::string>> expected;
  std::error_condition error = std::errc::no_such_file_or_directory;
};

class LsListing : public RealDirectoryTree,
                  public ::testing::WithParamInterface<LsCase> {};

TEST_P(LsListing, MatchesExpectation) {
  const LsCase& c = GetParam();
  const std::expected<std::vector<makebelieve::TreeEntry>, std::error_code>
      result = tree().ls_sync(c.input);

  if (!c.expected.has_value()) {
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), c.error) << result.error().message();
    return;
  }

  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(sorted_names(*result), *c.expected);
}

// Same split as StatusEntry above: content-matching listings (root, sub, the
// empty sub/deeper) are covered by MatchesAnEquivalentInMemoryDirectoryTree;
// these cases are for a normalising path spelling and for the error paths a
// whole-tree diff never reaches (it only calls ls() on paths whose status()
// already reported a directory).
INSTANTIATE_TEST_SUITE_P(
    RealDirectoryTree,
    LsListing,
    ::testing::Values(
        LsCase{"round_trip_through_nothing", "missing/../sub",
               std::vector<std::string>{"deeper", "nested.txt"}},
        // Listing a file is an error, as is listing what is not there.
        LsCase{"file", "hello.txt", std::nullopt, k_listing_a_file},
        LsCase{"nested_file", "sub/nested.txt", std::nullopt, k_listing_a_file},
        LsCase{"missing", "missing", std::nullopt}),
    [](const ::testing::TestParamInfo<LsCase>& info) {
      return std::string(info.param.label);
    });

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

class ReadSlice : public RealDirectoryTree,
                  public ::testing::WithParamInterface<ReadCase> {};

TEST_P(ReadSlice, ReturnsExpectedBytes) {
  const ReadCase& c = GetParam();
  const std::expected<std::string, std::error_code> result =
      makebelieve::DirectoryTreeUtil::read(tree(), c.input, c.offset, c.size);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(*result, c.expected);
}

INSTANTIATE_TEST_SUITE_P(
    RealDirectoryTree,
    ReadSlice,
    ::testing::Values(
        // Whole file, a prefix, and an interior slice.
        ReadCase{"whole_file", "hello.txt", 0, 11, "hello world"},
        ReadCase{"prefix", "hello.txt", 0, 5, "hello"},
        ReadCase{"offset", "hello.txt", 6, 5, "world"},
        // Asking for more than there is okay.
        ReadCase{"over_read", "hello.txt", 0, 64, "hello world"},
        ReadCase{"offset_and_over_read", "hello.txt", 6, 64, "world"},
        ReadCase{"offset_at_end", "hello.txt", 11, 8, ""},
        ReadCase{"offset_past_end", "hello.txt", 64, 8, ""},
        // Zero bytes asked for.
        ReadCase{"zero_size", "hello.txt", 3, 0, ""},
        ReadCase{"empty_file", "empty.txt", 0, 8, ""},
        // Bytes pass through untranslated: \r\n survives, so does an embedded
        // nul, so does 0xff.
        ReadCase{"binary", "binary.bin", 0, 4,
                 std::string{'\r', '\n', '\0', static_cast<char>(0xff)}},
        ReadCase{"binary_offset", "binary.bin", 2, 2,
                 std::string{'\0', static_cast<char>(0xff)}},
        ReadCase{"nested", "sub/nested.txt", 0, 6, "nested"},
        ReadCase{"round_trip_through_nothing", "missing/../hello.txt", 0, 5,
                 "hello"},
        // A zero-size read returns before the file is opened
        ReadCase{"zero_size_of_a_missing_file", "missing.txt", 0, 0, ""}),
    [](const ::testing::TestParamInfo<ReadCase>& info) {
      return std::string(info.param.label);
    });

struct ReadFailureCase {
  std::string_view label;
  Path input;
  makebelieve::Offset offset;
  std::size_t size;
  // nullopt where the platforms report different conditions.
  std::optional<std::errc> expected;
};

class ReadFailure : public RealDirectoryTree,
                    public ::testing::WithParamInterface<ReadFailureCase> {};

TEST_P(ReadFailure, FailsAsExpected) {
  const ReadFailureCase& c = GetParam();
  const std::expected<std::string, std::error_code> result =
      makebelieve::DirectoryTreeUtil::read(tree(), c.input, c.offset, c.size);

  ASSERT_FALSE(result.has_value());
  if (c.expected.has_value()) {
    EXPECT_EQ(result.error(), *c.expected);
  } else {
    EXPECT_TRUE(static_cast<bool>(result.error()))
        << "expected a real error code, got a default-constructed one";
  }
}

INSTANTIATE_TEST_SUITE_P(
    RealDirectoryTree,
    ReadFailure,
    ::testing::Values(
        // A missing leaf and a missing interior directory report different raw
        // values on Windows, but map to the same condition - which is why these
        // compare conditions and never .value().
        ReadFailureCase{"missing", "missing.txt", 0, 8,
                        std::errc::no_such_file_or_directory},
        ReadFailureCase{"missing_under_a_directory", "sub/missing.txt", 0, 8,
                        std::errc::no_such_file_or_directory},
        ReadFailureCase{"missing_interior_directory", "missing/nested.txt", 0,
                        8, std::errc::no_such_file_or_directory},
        // The negative-offset guard
        ReadFailureCase{"negative_offset", "hello.txt", -1, 8,
                        std::errc::invalid_argument},
        ReadFailureCase{"negative_offset_of_a_missing_file", "missing.txt", -1,
                        8, std::errc::invalid_argument},
        ReadFailureCase{"negative_offset_and_zero_size", "hello.txt", -1, 0,
                        std::errc::invalid_argument},
        // Reading a directory fails on both, but as EISDIR on Linux and
        // ERROR_ACCESS_DENIED on Windows, which are different conditions.
        ReadFailureCase{"directory", "sub", 0, 8, std::nullopt},
        ReadFailureCase{"root", "", 0, 8, std::nullopt},
        // ENOTDIR against ERROR_PATH_NOT_FOUND, likewise.
        ReadFailureCase{"file_used_as_a_directory", "hello.txt/nested", 0, 8,
                        std::nullopt}),
    [](const ::testing::TestParamInfo<ReadFailureCase>& info) {
      return std::string(info.param.label);
    });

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

// Whether @a diff says that anything may have changed, which a tree may say of
// any change.
bool lost_track(const makebelieve::DirectoryTreeDiff& diff) {
  return diff.changed_subtrees.contains(Path{});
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
      return lost_track(diff) || diff.changed_paths.contains(path) ||
             diff.changed_listings.contains(path) ||
             diff.changed_subtrees.contains(path);
    });
  }

  // Waits (bounded) until a diff names @a path as a file written.
  [[nodiscard]] bool wait_for_write(const Path& path) {
    return wait_for([&](const makebelieve::DirectoryTreeDiff& diff) {
      return lost_track(diff) || diff.changed_paths.contains(path);
    });
  }

  // Waits (bounded) until a diff names @a path as having come or gone.
  [[nodiscard]] bool wait_for_subtree(const Path& path) {
    return wait_for([&](const makebelieve::DirectoryTreeDiff& diff) {
      return lost_track(diff) || diff.changed_subtrees.contains(path);
    });
  }

  // Waits (bounded) until a diff names @a directory's entries as changed.
  [[nodiscard]] bool wait_for_child_list(const Path& directory) {
    return wait_for([&](const makebelieve::DirectoryTreeDiff& diff) {
      return lost_track(diff) || diff.changed_listings.contains(directory);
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
  const std::filesystem::path staging = make_temp_directory();
  ASSERT_FALSE(staging.empty());
  const std::filesystem::path outside = staging / "arriving";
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

  std::error_code ignored;
  std::filesystem::remove_all(staging, ignored);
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

// How many renames are sure to be more than the system queues for a watch.
int renames_to_overflow() {
#ifdef _WIN32
  // Each is two records of over 32 bytes, in a 64KiB buffer.
  return 2'000;
#else
  // Each is two events.
  int queued = 16'384;
  std::ifstream("/proc/sys/fs/inotify/max_queued_events") >> queued;
  return (queued / 2) + 1'000;
#endif
}

// More changes than the system will queue are reported as the root, which
// stands for everything.
TEST_F(RealDirectoryTree, ReportsTheRootWhenItLosesTrackOfWhatChanged) {
  ChangeLog log;
  std::promise<void> busy;
  std::promise<void> release;
  bool first = true;
  const makebelieve::Subscription subscription = tree().subscribe_to_changes(
      [&, record = log.callback()](const makebelieve::DirectoryTreeDiff& diff) {
        if (std::exchange(first, false)) {
          busy.set_value();
          release.get_future().wait();
        }
        record(diff);
      });
  write_file(root() / "hello.txt", "changed");
  ASSERT_EQ(busy.get_future().wait_for(std::chrono::seconds(10)),
            std::future_status::ready);

  // Nothing is taken off the queue meanwhile.
  std::error_code error;
  for (int i = 0; i < renames_to_overflow() && !error; ++i) {
    std::filesystem::rename(root() / (i % 2 == 0 ? "empty.txt" : "moved.txt"),
                            root() / (i % 2 == 0 ? "moved.txt" : "empty.txt"),
                            error);
  }
  std::filesystem::create_directories(root() / "late" / "inner");
  release.set_value();
  ASSERT_FALSE(error) << error.message();
  ASSERT_TRUE(log.wait_for(lost_track));

  // A directory whose own arrival was lost is watched all the same.
  write_file(root() / "late" / "inner" / "file.txt", "late");
  EXPECT_TRUE(log.wait_for([](const makebelieve::DirectoryTreeDiff& diff) {
    return diff.changed_subtrees.contains("late/inner/file.txt");
  }));
}

class RealDirectoryTreeWithAMissingRoot : public ::testing::Test {
 protected:
  void SetUp() override {
    const std::filesystem::path parent = make_temp_directory();
    ASSERT_FALSE(parent.empty()) << "could not create a temp directory";
    m_parent = parent;
    m_root = parent / "never_created";
  }

  void TearDown() override {
    std::error_code ignored;
    std::filesystem::remove_all(m_parent, ignored);
  }

  const std::filesystem::path& root() const { return m_root; }

 private:
  std::filesystem::path m_parent;
  std::filesystem::path m_root;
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
