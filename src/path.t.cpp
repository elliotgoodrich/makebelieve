// SPDX-License-Identifier: MIT
#include "path.hpp"

#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <filesystem>
#include <format>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace makebelieve {
namespace {

static_assert(sizeof(Path) == sizeof(void*));
static_assert(std::is_trivially_copyable_v<Path>);
static_assert(std::is_convertible_v<ScopedPath, Path>);
static_assert(sizeof(ScopedPath) == 2 * sizeof(void*));
static_assert(!std::is_move_constructible_v<PathPool>);
static_assert(!std::is_convertible_v<decltype("src"), Path>);

TEST(PathFormat, ScopedAndOrdinaryPaths) {
  PathPool paths;
  auto file = paths / "src" / "資料" / "😀.txt";
  std::string report = "file: ";
  std::format_to(std::back_inserter(report), "{} ({:f})", file, file);
  EXPECT_EQ(report, "file: src/資料/😀.txt (😀.txt)");
  Path borrowed = file;
  EXPECT_EQ(std::format("{}", borrowed), "src/資料/😀.txt");
#ifdef _WIN32
  EXPECT_EQ(std::format("{:n}", file), "src\\資料\\😀.txt");
#else
  EXPECT_EQ(std::format("{:n}", file), "src/資料/😀.txt");
  EXPECT_EQ(std::format("{}", paths.intern("a/\xff")), "a/\xff");
#endif
}

TEST(PathFormat, SeparatorsFollowPlatformParsingRules) {
  PathPool pool;
  auto mixed = pool.intern(u8"src\\資料/file");
  auto generic = pool.intern(u8"src/資料/file");
  EXPECT_EQ(std::format("{}", generic), "src/資料/file");
#ifdef _WIN32
  EXPECT_EQ(mixed, generic);
  EXPECT_EQ(std::format("{}", mixed), "src/資料/file");
  EXPECT_EQ(std::format("{:n}", mixed), "src\\資料\\file");
#else
  EXPECT_NE(mixed, generic);
  EXPECT_EQ(std::format("{}", mixed), "src\\資料/file");
#endif
}

TEST(PathFormat, EmptyTrailingAndInvalidFormats) {
  Path empty;
  EXPECT_EQ(std::format("{}|{:n}|{:f}", empty, empty, empty), "||");
  PathPool paths;
  Path dir = paths.intern("a/b/");
  EXPECT_EQ(std::format("{}|{:f}", dir, dir), "a/b/|");
  EXPECT_THROW((void)std::vformat("{:nf}", std::make_format_args(dir)),
               std::format_error);
}

TEST(PathFormat, DeepPathAndSurrogatePairAcrossChunkBoundary) {
  PathPool pool;
  std::string prefix;
  auto parent = pool.root();
  for (int i = 0; i < 64; ++i) {
    prefix += "dir/";
    parent = parent / "dir";
  }
  parent = parent / "end";
  const auto name = std::string(127, 'x') + "😀.txt";
  PathPool scope(parent, name);
  auto file = scope.root();
  EXPECT_EQ(std::format("{}", file), prefix + "end/" + name);
  EXPECT_EQ(std::format("{:f}", file), name);
}

TEST(ScopedPath, DescendantsShareScopeAndNativeCopySurvives) {
  PathPool paths;
  auto root = paths / "foo";
  EXPECT_EQ(root, paths.intern("foo"));
  EXPECT_EQ(root, paths.root() / "foo");
  std::filesystem::path saved;
  {
    PathPool tmp(root, std::string("random"));
    auto p = tmp.root();
    auto q = tmp / "thing.txt";
    static_assert(std::is_same_v<decltype(p), ScopedPath>);
    static_assert(std::is_same_v<decltype(q), ScopedPath>);
    EXPECT_EQ(q, p / "thing.txt");
    EXPECT_EQ(p.parent(), root);
    EXPECT_EQ(tmp.intern({}), p);
    EXPECT_EQ(tmp.find(""), p);
    EXPECT_FALSE(tmp.find(root, p.filename()));
    EXPECT_EQ(tmp.find("thing.txt"), q);
    EXPECT_EQ(tmp.find({}, q.filename()), q);
    EXPECT_EQ(tmp.intern({}, q.filename()), q);
    EXPECT_EQ(tmp.longest_prefix("missing"), p);
    EXPECT_EQ(tmp.longest_prefix("thing.txt/other"), q);
    EXPECT_EQ(tmp.intern("dir/file"), tmp / "dir" / "file");
    EXPECT_EQ(tmp.size(), 4U);
    EXPECT_THROW((void)(p / "a/b"), std::invalid_argument);
    saved = q.native();
  }
  EXPECT_EQ(saved, "foo/random/thing.txt");
  EXPECT_EQ(root.native(), "foo");
  EXPECT_EQ(paths.size(), 1U);
  EXPECT_FALSE(paths.find("foo/random"));
  EXPECT_THROW((void)PathPool(root, "a/b"), std::invalid_argument);
  EXPECT_THROW((void)PathPool(root, ""), std::invalid_argument);
}

TEST(ScopedPath, IsolatedFromParentAndSiblingPools) {
  PathPool permanent;
  auto root = permanent / "root";
  PathPool first(root, "資料");
  auto file = first / "😀.txt";
  {
    PathPool second(root, std::filesystem::path(u8"別").native());
    auto other = second / std::filesystem::path(u8"😀.txt").native();
    EXPECT_NE(file, other);
    EXPECT_EQ(other.native(), std::filesystem::path(u8"root/別/😀.txt"));
  }
  EXPECT_EQ(file.native(), std::filesystem::path(u8"root/資料/😀.txt"));
  EXPECT_EQ(permanent.size(), 1U);
  EXPECT_FALSE(permanent.find(file.native()));
}

TEST(PathPool, RejectsExistingAndLiveSubtreesUntilReleased) {
  PathPool paths;
  auto src = paths / "src";
  auto existing = paths.intern("src/taken/file");
  EXPECT_THROW((void)PathPool(src, std::string("taken")),
               std::invalid_argument);
  EXPECT_EQ(paths.find("src/taken/file"), existing);
  {
    PathPool tmp(src, "資料");
    EXPECT_THROW((void)PathPool(src, std::filesystem::path(u8"資料").native()),
                 std::invalid_argument);
    EXPECT_THROW((void)(src / "資料"), std::invalid_argument);
    EXPECT_THROW((void)paths.intern(u8"src/資料/file"), std::invalid_argument);
    PathPool other(paths / "other", "資料");
    EXPECT_NE(tmp.root(), other.root());
  }
  PathPool reused(src, "資料");
  EXPECT_EQ(reused.root().parent(), src);
}

TEST(ScopedPath, SlicedHandlesBorrowButCannotExtendAnotherPool) {
  PathPool permanent;
  auto root = permanent / "root";
  PathPool tmp(root, "tmp");
  auto dir = tmp.root();
  const Path borrowed = dir;
  EXPECT_EQ(borrowed, dir);
  EXPECT_EQ(std::hash<Path>{}(dir), std::hash<Path>{}(borrowed));
  EXPECT_EQ((dir / "file").parent(), borrowed);
  EXPECT_TRUE(dir.is_within(root));
  EXPECT_THROW((void)permanent.intern(borrowed, root.filename()),
               std::invalid_argument);
  EXPECT_EQ(permanent.size(), 1U);
}

TEST(PathPool, ComponentWidthsRoundTripWithoutTruncation) {
  PathPool pool;
  for (const auto length : {1, 255, 256, 65535}) {
    const std::filesystem::path::string_type name(length, 'x');
    const auto path = pool / name;
    EXPECT_EQ(path.filename(), name);
    EXPECT_EQ(path.native().native(), name);
    EXPECT_EQ(pool.find({}, name), path);
    EXPECT_EQ((path / "child").parent(), path);
  }
  const std::filesystem::path::string_type too_long(65536, 'x');
  EXPECT_THROW((void)(pool / too_long), std::length_error);
}

TEST(PathPool, RejectsDepthOverflow) {
  PathPool pool;
  auto path = pool.root();
  for (int i = 0; i < 65535; ++i) {
    path = path / "d";
  }
  EXPECT_EQ(path.depth(), 65535U);
  EXPECT_THROW((void)(path / "x"), std::length_error);
  EXPECT_EQ(pool.size(), 65535U);
}

TEST(PathPool, SharedParentsSurviveGrowth) {
  PathPool pool;
  EXPECT_EQ(pool.intern({}), Path{});
  const auto file = pool.intern("src/dir/main");
  const auto dir = pool.intern("src/dir");
  EXPECT_EQ(file.parent(), dir);
  EXPECT_EQ(file.depth(), 3U);
  EXPECT_TRUE(file.is_within(dir));
  EXPECT_TRUE(file.is_within(file));
  EXPECT_FALSE(dir.is_within(file));
  EXPECT_TRUE(file.is_within({}));
  for (int i = 0; i < 10000; ++i) {
    (void)pool.intern(dir, std::filesystem::path(std::to_string(i)).native());
  }
  EXPECT_EQ(pool.find(dir, file.filename()), file);
  EXPECT_EQ(pool.intern("src//dir/main"), file);
  EXPECT_EQ(pool.size(), 10003U);
  EXPECT_EQ(file.native(), "src/dir/main");
  EXPECT_EQ(dir.native(file.filename()), file.native());
  EXPECT_EQ(Path{}.native(file.filename()), "main");
  const std::filesystem::path borrowed(u8"未登録😀");
  EXPECT_EQ(dir.native(borrowed.native()), dir.native() / borrowed);
  EXPECT_FALSE(pool.find(dir, borrowed.native()));
  EXPECT_EQ(pool.longest_prefix("src/dir/other/file"), dir);
  EXPECT_FALSE(pool.find("src/missing"));
  EXPECT_FALSE(pool.find("/absolute"));
  EXPECT_THROW((void)pool.intern("/absolute"), std::invalid_argument);
  EXPECT_EQ(pool.size(), 10003U);
}

TEST(PathPool, NativeCodeUnitsRoundTrip) {
  PathPool pool;
  for (const std::filesystem::path& input : std::vector<std::filesystem::path>{
           u8"資料/東京/😀.cpp", u8"café/e\u0301", u8"資料/東京/", "a/b/.",
           "a/b/.."}) {
    const Path path = pool.intern(input);
    EXPECT_EQ(path.native(), input);
    EXPECT_EQ(path.filename(), input.filename().native());
    EXPECT_EQ(pool.find(input), path);
    EXPECT_EQ(pool.intern(path.native()), path);
  }
  EXPECT_NE(pool.intern(u8"é"), pool.intern(u8"e\u0301"));
#ifdef _WIN32
  EXPECT_EQ(pool.intern(L"資料\\東京\\😀.cpp"),
            pool.intern(u8"資料/東京/😀.cpp"));
#else
  EXPECT_EQ(pool.intern("a/\xff\\b").native().native(), "a/\xff\\b");
#endif
}

TEST(PathPool, DefaultContainersKeepDistinctPoolIdentities) {
  PathPool first;
  PathPool second;
  std::map<Path, int> ordered;
  std::unordered_map<Path, int> hashed;
  for (auto* pool : {&first, &second}) {
    ++ordered[*pool / "dir" / "file"];
    ++hashed[*pool / "dir" / "file"];
  }
  EXPECT_EQ(ordered.size(), 2U);
  EXPECT_EQ(hashed.size(), 2U);
}

TEST(PathPool, OrderMatchesRelativeFilesystemPaths) {
  PathPool pool;
  const std::vector<std::filesystem::path> paths{
      "", "a", "a/", "a/b", "a/b/c", "a/bb", "a/c", "a.txt", "z", u8"猫"};
  for (const auto& a : paths) {
    for (const auto& b : paths) {
      EXPECT_EQ(std::less<Path>{}(pool.intern(a), pool.intern(b)), a < b);
    }
  }
}

TEST(PathPool, OneIdentityAcrossConcurrentFirstInsertions) {
  PathPool pool;
  std::array<Path, 8> results;
  std::barrier start(static_cast<std::ptrdiff_t>(results.size()));
  {
    std::vector<std::jthread> workers;
    workers.reserve(results.size());
    for (auto& result : results) {
      workers.emplace_back([&] {
        start.arrive_and_wait();
        result = pool.intern(u8"共同/😀.txt");
      });
    }
  }
  for (const Path path : results) {
    EXPECT_EQ(path, results.front());
  }
  EXPECT_EQ(pool.size(), 2U);
}

}  // namespace
}  // namespace makebelieve
