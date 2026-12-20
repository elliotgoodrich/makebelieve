// SPDX-License-Identifier: MIT
#include "directorytree.hpp"

#include "directorytreeutil.hpp"
#include "inmemorydirectorytree.hpp"
#include "iocontext.hpp"
#include "realdirectorytree.hpp"
#include "testsupport.hpp"
#include "testsupportutil.hpp"

#include <gtest/gtest.h>

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

// What every DirectoryTree holding real content does alike, run against each
// of them over TestSupportUtil::write_sample()'s content. A case whose answer
// depends on the tree is instantiated for that tree alone.

namespace {
using makebelieve::DirectoryTreeUtil;
using makebelieve::Path;
using ::testing::Combine;
using ::testing::Values;

enum class Backend { InMemory, Real };

template <class Case>
class SampleTree : public ::testing::TestWithParam<std::tuple<Backend, Case>> {
 protected:
  void SetUp() override {
    if (std::get<Backend>(this->GetParam()) == Backend::InMemory) {
      auto tree = std::make_unique<makebelieve::InMemoryDirectoryTree>();
      makebelieve::TestSupportUtil::write_sample(*tree);
      m_tree = std::move(tree);
    } else {
      static makebelieve::IoContext io;
      m_root.emplace();
      makebelieve::TestSupportUtil::write_sample(m_root->path());
      m_tree =
          std::make_unique<makebelieve::RealDirectoryTree>(m_root->path(), io);
    }
  }

  const makebelieve::DirectoryTree& tree() const { return *m_tree; }
  const Case& param() const { return std::get<Case>(this->GetParam()); }

 private:
  // Only for the real tree, which it outlives.
  std::optional<makebelieve::TemporaryDirectory> m_root;
  std::unique_ptr<makebelieve::DirectoryTree> m_tree;
};

const auto k_every_backend = Values(Backend::InMemory, Backend::Real);

// Names an instance for its backend and its case's label.
constexpr auto k_instance_name = [](const auto& info) {
  const auto& [backend, c] = info.param;
  return (backend == Backend::InMemory ? "InMemory_" : "Real_") +
         std::string(c.label);
};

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

// ---------------------------------------------------------------------------
// status()
// ---------------------------------------------------------------------------

enum class Kind { File, Directory, Error };

struct StatusCase {
  std::string_view label;
  Path input;
  Kind expected;
  std::size_t size = 0;
  std::errc error = std::errc::no_such_file_or_directory;
};

class StatusEntry : public SampleTree<StatusCase> {};

TEST_P(StatusEntry, MatchesExpectation) {
  const StatusCase& c = param();
  const std::expected<makebelieve::EntryInfo, std::error_code> result =
      DirectoryTreeUtil::status(tree(), c.input);

  if (c.expected == Kind::Error) {
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), c.error) << result.error().message();
    return;
  }

  ASSERT_TRUE(result.has_value()) << result.error().message();
  const auto* file = std::get_if<makebelieve::FileInfo>(&*result);
  ASSERT_EQ(file != nullptr, c.expected == Kind::File);
  if (file != nullptr) {
    EXPECT_EQ(file->size, c.size);
  }
}

INSTANTIATE_TEST_SUITE_P(
    EveryBackend,
    StatusEntry,
    Combine(
        k_every_backend,
        Values(StatusCase{"dot_is_the_root", ".", Kind::Directory},
               StatusCase{"up_from_a_directory", "sub/..", Kind::Directory},
               StatusCase{"up_from_a_missing_directory", "missing/..",
                          Kind::Directory},
               // Normalisation that lands back on a file.
               StatusCase{"leading_dot", "./hello.txt", Kind::File, 11},
               StatusCase{"round_trip", "sub/../hello.txt", Kind::File, 11},
               // Accepted even though `missing` does not exist - normalisation
               // is purely lexical and never consults the tree.
               StatusCase{"round_trip_through_nothing", "missing/../hello.txt",
                          Kind::File, 11},
               StatusCase{"missing", "missing.txt", Kind::Error},
               StatusCase{"missing_under_a_directory", "sub/missing.txt",
                          Kind::Error})),
    k_instance_name);

// The kind and size of every entry, by its canonical path. The real tree is
// held to the same by
// RealDirectoryTree.MatchesAnEquivalentInMemoryDirectoryTree.
INSTANTIATE_TEST_SUITE_P(
    InMemoryOnly,
    StatusEntry,
    Combine(Values(Backend::InMemory),
            Values(StatusCase{"empty_is_the_root", "", Kind::Directory},
                   StatusCase{"file", "hello.txt", Kind::File, 11},
                   StatusCase{"empty_file", "empty.txt", Kind::File, 0},
                   StatusCase{"binary_file", "binary.bin", Kind::File, 4},
                   StatusCase{"directory", "sub", Kind::Directory},
                   StatusCase{"nested_directory", "sub/deeper",
                              Kind::Directory},
                   StatusCase{"nested_file", "sub/nested.txt", Kind::File, 6})),
    k_instance_name);

// A failure is reported as the OS gave it.
INSTANTIATE_TEST_SUITE_P(
    RealOnly,
    StatusEntry,
    Combine(Values(Backend::Real),
            Values(StatusCase{"file_used_as_a_directory", "hello.txt/nested",
                              Kind::Error, 0, k_through_a_file})),
    k_instance_name);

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

class LsListing : public SampleTree<LsCase> {};

TEST_P(LsListing, MatchesExpectation) {
  const LsCase& c = param();
  const std::expected<std::vector<makebelieve::TreeEntry>, std::error_code>
      result = DirectoryTreeUtil::ls(tree(), c.input);

  if (!c.expected.has_value()) {
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error(), c.error) << result.error().message();
    return;
  }

  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(makebelieve::TestSupportUtil::sorted_names(*result), *c.expected);
}

INSTANTIATE_TEST_SUITE_P(
    EveryBackend,
    LsListing,
    Combine(k_every_backend,
            Values(LsCase{"round_trip_through_nothing", "missing/../sub",
                          std::vector<std::string>{"deeper", "nested.txt"}},
                   LsCase{"missing", "missing", std::nullopt})),
    k_instance_name);

// As for StatusEntry, the listings by canonical path are checked for the real
// tree by RealDirectoryTree.MatchesAnEquivalentInMemoryDirectoryTree.
INSTANTIATE_TEST_SUITE_P(
    InMemoryOnly,
    LsListing,
    Combine(Values(Backend::InMemory),
            Values(LsCase{"root", "",
                          std::vector<std::string>{"binary.bin", "empty.txt",
                                                   "hello.txt", "sub"}},
                   LsCase{"dot", ".",
                          std::vector<std::string>{"binary.bin", "empty.txt",
                                                   "hello.txt", "sub"}},
                   LsCase{"subdirectory", "sub",
                          std::vector<std::string>{"deeper", "nested.txt"}},
                   // An existing but empty directory succeeds with no entries,
                   // which must stay distinguishable from an error.
                   LsCase{"empty_directory", "sub/deeper",
                          std::vector<std::string>{}},
                   LsCase{"file", "hello.txt", std::nullopt},
                   LsCase{"nested_file", "sub/nested.txt", std::nullopt})),
    k_instance_name);

INSTANTIATE_TEST_SUITE_P(
    RealOnly,
    LsListing,
    Combine(Values(Backend::Real),
            Values(LsCase{"file", "hello.txt", std::nullopt, k_listing_a_file},
                   LsCase{"nested_file", "sub/nested.txt", std::nullopt,
                          k_listing_a_file})),
    k_instance_name);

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

class ReadSlice : public SampleTree<ReadCase> {};

TEST_P(ReadSlice, ReturnsExpectedBytes) {
  const ReadCase& c = param();
  const std::expected<std::string, std::error_code> result =
      DirectoryTreeUtil::read(tree(), c.input, c.offset, c.size);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(*result, c.expected);
}

INSTANTIATE_TEST_SUITE_P(
    EveryBackend,
    ReadSlice,
    Combine(k_every_backend,
            Values(
                // Whole file, a prefix, and an interior slice.
                ReadCase{"whole_file", "hello.txt", 0, 11, "hello world"},
                ReadCase{"prefix", "hello.txt", 0, 5, "hello"},
                ReadCase{"offset", "hello.txt", 6, 5, "world"},
                // Asking for more than there is okay.
                ReadCase{"over_read", "hello.txt", 0, 64, "hello world"},
                ReadCase{"offset_and_over_read", "hello.txt", 6, 64, "world"},
                ReadCase{"offset_at_end", "hello.txt", 11, 8, ""},
                ReadCase{"offset_past_end", "hello.txt", 64, 8, ""},
                ReadCase{"empty_file", "empty.txt", 0, 8, ""},
                // Bytes pass through untranslated: \r\n survives, so does an
                // embedded nul, so does 0xff.
                ReadCase{
                    "binary", "binary.bin", 0, 4,
                    std::string{'\r', '\n', '\0', static_cast<char>(0xff)}},
                ReadCase{"binary_offset", "binary.bin", 2, 2,
                         std::string{'\0', static_cast<char>(0xff)}},
                ReadCase{"nested", "sub/nested.txt", 0, 6, "nested"},
                ReadCase{"round_trip_through_nothing", "missing/../hello.txt",
                         0, 5, "hello"})),
    k_instance_name);

struct ReadFailureCase {
  std::string_view label;
  Path input;
  // nullopt where the platforms report different conditions.
  std::optional<std::errc> expected;
};

class ReadFailure : public SampleTree<ReadFailureCase> {};

TEST_P(ReadFailure, FailsAsExpected) {
  const ReadFailureCase& c = param();
  const std::expected<std::string, std::error_code> result =
      DirectoryTreeUtil::read(tree(), c.input, 0, 8);

  ASSERT_FALSE(result.has_value());
  if (c.expected.has_value()) {
    EXPECT_EQ(result.error(), *c.expected);
  } else {
    EXPECT_TRUE(static_cast<bool>(result.error()))
        << "expected a real error code, got a default-constructed one";
  }
}

// A missing leaf and a missing interior directory report different raw values
// on Windows, but map to the same condition - which is why these compare
// conditions and never .value().
INSTANTIATE_TEST_SUITE_P(
    EveryBackend,
    ReadFailure,
    Combine(k_every_backend,
            Values(ReadFailureCase{"missing", "missing.txt",
                                   std::errc::no_such_file_or_directory},
                   ReadFailureCase{"missing_under_a_directory",
                                   "sub/missing.txt",
                                   std::errc::no_such_file_or_directory},
                   ReadFailureCase{"missing_interior_directory",
                                   "missing/nested.txt",
                                   std::errc::no_such_file_or_directory})),
    k_instance_name);

INSTANTIATE_TEST_SUITE_P(
    InMemoryOnly,
    ReadFailure,
    Combine(Values(Backend::InMemory),
            Values(ReadFailureCase{"directory", "sub",
                                   std::errc::is_a_directory},
                   ReadFailureCase{"root", "", std::errc::is_a_directory})),
    k_instance_name);

INSTANTIATE_TEST_SUITE_P(
    RealOnly,
    ReadFailure,
    Combine(Values(Backend::Real),
            Values(
                // Reading a directory fails on both platforms, but as EISDIR
                // on Linux and ERROR_ACCESS_DENIED on Windows, which are
                // different conditions.
                ReadFailureCase{"directory", "sub", std::nullopt},
                ReadFailureCase{"root", "", std::nullopt},
                // ENOTDIR against ERROR_PATH_NOT_FOUND, likewise.
                ReadFailureCase{"file_used_as_a_directory", "hello.txt/nested",
                                std::nullopt})),
    k_instance_name);

}  // namespace
