// SPDX-License-Identifier: MIT
#include "path.hpp"

#include <gtest/gtest.h>

#include <array>
#include <barrier>
#include <cstddef>
#include <filesystem>
#include <format>
#include <iterator>
#include <map>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace makebelieve {
namespace {

static_assert(sizeof(Path) == sizeof(void*));
static_assert(std::is_nothrow_move_constructible_v<Path>);
static_assert(!std::is_convertible_v<std::filesystem::path, Path>);
static_assert(std::is_convertible_v<std::string_view, Path>);
static_assert(std::is_convertible_v<std::string, Path>);
static_assert(std::is_convertible_v<PathName, Path>);
static_assert(std::is_convertible_v<PathString, Path>);

TEST(Path, ImplicitTextConversionsAndJoinsUseTheSameEncoding) {
  const std::string text = "資料/./file";
  const PathString native = std::filesystem::path(u8"資料/./file").native();
  const Path file = "資料/file";
  const Path base = "base";
  for (const Path& path : std::array<Path, 4>{text, std::string_view(text),
                                              native, PathName(native)}) {
    EXPECT_EQ(path, file);
  }
  EXPECT_EQ(base / text, base / file);
  EXPECT_EQ(base / native, base / file);
  EXPECT_EQ(base / std::string("../other"), Path("other"));
#ifdef _WIN32
  const Path wide = L"資料/file";
  EXPECT_EQ(wide, file);
  EXPECT_EQ(base / L"../other", Path("other"));
#endif
}

PathString native_text(const std::filesystem::path& path) {
  return path.native();
}

PathString preferred(std::filesystem::path path) {
  return path.make_preferred().native();
}

TEST(Path, LoadNativeReusesStorageAndReplacesTheContents) {
  const Path file =
      Path::intern(native_text(u8"src/資料/long-filename-😀.cpp"));
  PathString buffer;
  file.load_native(&buffer);
  EXPECT_EQ(buffer, preferred(u8"src/資料/long-filename-😀.cpp"));
  const std::size_t capacity = buffer.capacity();

  file.parent().load_native(&buffer, file.filename());
  EXPECT_EQ(buffer, file.native());
  Path{}.load_native(&buffer, file.filename());
  EXPECT_EQ(buffer, file.filename());
  Path{}.load_native(&buffer);
  EXPECT_TRUE(buffer.empty());
  EXPECT_GE(buffer.capacity(), capacity);

  Path::intern(native_text("src/")).load_native(&buffer);
  EXPECT_EQ(buffer, preferred("src"));
}

TEST(PathFormat, UnicodeAndNativeSeparators) {
  const Path file = Path("src") / "資料" / "😀.txt";
  std::string report = "file: ";
  std::format_to(std::back_inserter(report), "{} ({:f})", file, file);
  EXPECT_EQ(report, "file: src/資料/😀.txt (😀.txt)");
  EXPECT_EQ(std::format("{}", file), "src/資料/😀.txt");
#ifdef _WIN32
  EXPECT_EQ(std::format("{:n}", file), "src\\資料\\😀.txt");
#else
  EXPECT_EQ(std::format("{:n}", file), "src/資料/😀.txt");
  EXPECT_EQ(std::format("{}", Path::intern("a/\xff")), "a/\xff");
#endif
}

TEST(PathFormat, SeparatorsFollowPlatformParsingRules) {
  const Path mixed = Path::intern(native_text(u8"src\\資料/file"));
  const Path generic = Path::intern(native_text(u8"src/資料/file"));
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
  Path dir = Path::intern(native_text("a/b/"));
  EXPECT_EQ(std::format("{}|{:f}", dir, dir), "a/b|b");
  EXPECT_THROW((void)std::vformat("{:nf}", std::make_format_args(dir)),
               std::format_error);
}

TEST(PathFormat, DeepPathAndSurrogatePairAcrossChunkBoundary) {
  std::string prefix;
  Path parent;
  for (int i = 0; i < 64; ++i) {
    prefix += "dir/";
    parent = parent / "dir";
  }
  parent = parent / "end";
  const std::string name = std::string(127, 'x') + "😀.txt";
  const Path file = parent / name;
  EXPECT_EQ(std::format("{}", file), prefix + "end/" + name);
  EXPECT_EQ(std::format("{:f}", file), name);
}

TEST(Path, ComponentNamesAreValidatedAndCopied) {
  const Path parent = "parent";
  PathString name = native_text("child");
  const Path child = Path::intern(parent, name);
  name.clear();
  EXPECT_EQ(child, parent / "child");
  EXPECT_THROW((void)Path::intern(parent, {}), std::invalid_argument);
  EXPECT_THROW((void)Path::intern(parent, native_text("a/b")),
               std::invalid_argument);
}

TEST(Path, LookupUsesBothParentAndBorrowedName) {
  const Path root = Path("lookup") / std::to_string(Path::component_count());
  const Path left = root / "left";
  const Path right = root / "right";
  const PathString storage = native_text("child-extra");
  const PathName name = PathName(storage).substr(0, 5);
  const Path child = left / "child";
  const std::size_t before = Path::component_count();
  EXPECT_EQ(Path::find(left, name), child);
  EXPECT_FALSE(Path::find(right, name));
  EXPECT_FALSE(Path::find(left, storage));
  EXPECT_EQ(Path::intern(left, name), child);
  EXPECT_EQ(Path::component_count(), before);

  const Path sibling = Path::intern(right, name);
  EXPECT_NE(sibling, child);
  EXPECT_EQ(Path::find(right, name), sibling);
  EXPECT_EQ(Path::find(left, name), child);
  EXPECT_EQ(Path::component_count(), before + 1);
}

TEST(Path, ComponentWidthsRoundTripWithoutTruncation) {
  for (const int length : {1, 255, 256, 65535}) {
    const PathString name(length, 'x');
    const Path path = name;
    EXPECT_EQ(path.filename(), name);
    EXPECT_EQ(path.native(), name);
    EXPECT_EQ(Path::find({}, name), path);
    EXPECT_EQ((path / "child").parent(), path);
  }
  const PathString too_long(65536, 'x');
  EXPECT_THROW((void)Path(too_long), std::length_error);
}

TEST(Path, RejectsDepthOverflow) {
  Path path;
  for (int i = 0; i < 65535; ++i) {
    path = path / "d";
  }
  EXPECT_EQ(path.depth(), 65535U);
  EXPECT_THROW((void)(path / "x"), std::length_error);
}

TEST(Path, AppendsInternedPathsInOrder) {
  Path suffix;
  std::string text;
  for (int i = 0; i < 64; ++i) {
    suffix = suffix / std::to_string(i);
    text += std::to_string(i) + "/";
  }
  const Path base = "base";
  EXPECT_EQ(Path{} / suffix, suffix);
  EXPECT_EQ(base / Path{}, base);
  EXPECT_EQ(base / "dir/" / suffix / "file", base / "dir" / text / "file");
  EXPECT_EQ(base / (suffix / "file/"), base / text / "file/");
}

TEST(Path, SlashInternsRelativePaths) {
  const Path dir = "src/資料";
  const Path file = dir / "sub" / "file";
  EXPECT_EQ(Path("src//資料/sub/file"), file);
  EXPECT_EQ(dir / "sub/file", file);
  EXPECT_EQ(dir / native_text("sub//file"), file);
  EXPECT_EQ(Path{} / std::filesystem::path(u8"src/資料/sub/file"), file);
  EXPECT_EQ(dir / std::filesystem::path("sub/file"), file);
  const std::filesystem::path missing(u8"src/資料/missing");
  EXPECT_FALSE(Path::find(missing));
  EXPECT_EQ(Path::longest_prefix(missing), dir);
  EXPECT_FALSE(Path::find(missing));
  EXPECT_EQ(Path(""), Path{});
  EXPECT_EQ(dir / "", dir);
  EXPECT_EQ(dir / "sub/" / "file", file);
  EXPECT_EQ(dir / "sub/" / "", dir / "sub");
  EXPECT_EQ(dir / "sub/file/", file);
#ifdef _WIN32
  EXPECT_EQ(dir / "sub\\file", file);
#else
  EXPECT_NE(dir / "sub\\file", file);
#endif
}

TEST(Path, NativeViewsEndAtTheirDeclaredLength) {
  const PathString text = native_text("dir/file/extra");
  const PathName view = PathName(text).substr(0, 8);
  const Path file = Path("dir") / "file";
  EXPECT_EQ(Path::intern(view), file);
  EXPECT_EQ(Path::find(view), file);
  EXPECT_EQ(Path::longest_prefix(view), file);
}

TEST(Path, RootedPathsAreRejected) {
  const std::size_t before = Path::component_count();
#ifdef _WIN32
  for (const PathName path : {L"/file", L"\\file", L"C:", L"z:relative",
                              L"C:\\file", L"\\\\server\\share"}) {
#else
  for (const PathName path : {"/file", "//server/share"}) {
#endif
    EXPECT_THROW((void)Path::intern(path), std::invalid_argument);
    EXPECT_THROW((void)Path(path), std::invalid_argument);
    EXPECT_FALSE(Path::find(path));
    EXPECT_TRUE(Path::longest_prefix(path).empty());
  }
  EXPECT_EQ(Path::component_count(), before);
#ifndef _WIN32
  EXPECT_EQ(Path::intern("C:relative"), Path("C:relative"));
  EXPECT_EQ(Path::intern("\\file"), Path("\\file"));
#endif
}

TEST(Path, SharedParentsSurviveGrowth) {
  EXPECT_EQ(Path::intern({}), Path{});
  const Path file = Path::intern(native_text("src/dir/main"));
  const Path dir = Path::intern(native_text("src/dir"));
  EXPECT_EQ(file.parent(), dir);
  EXPECT_EQ(file.depth(), 3U);
  EXPECT_TRUE(file.is_within(dir));
  EXPECT_TRUE(file.is_within(file));
  EXPECT_FALSE(dir.is_within(file));
  EXPECT_TRUE(file.is_within({}));
  const Path batch = dir / std::to_string(Path::component_count());
  const std::size_t before = Path::component_count();
  std::vector<Path> children;
  for (int i = 0; i < 10000; ++i) {
    children.push_back(batch / std::to_string(i));
  }
  EXPECT_EQ(Path::find(dir, file.filename()), file);
  EXPECT_EQ(Path::intern(native_text("src//dir/main")), file);
  EXPECT_EQ(Path::component_count(), before + 10000U);
  EXPECT_EQ(file.native(), preferred("src/dir/main"));
  EXPECT_EQ(dir.native(file.filename()), file.native());
  EXPECT_EQ(Path{}.native(file.filename()), preferred("main"));
  const std::filesystem::path borrowed(u8"未登録😀");
  EXPECT_EQ(dir.native(borrowed.native()),
            preferred(std::filesystem::path("src/dir") / borrowed));
  EXPECT_FALSE(Path::find(dir, borrowed.native()));
  EXPECT_EQ(Path::longest_prefix(native_text("src/dir/other/file")), dir);
  EXPECT_FALSE(Path::find(native_text("src/missing")));
  EXPECT_EQ(Path::component_count(), before + 10000U);
  children.clear();
  EXPECT_EQ(Path::component_count(), before);
}

TEST(Path, EquivalentSpellingsShareOneCanonicalPath) {
  const Path file = "a/b";
  const std::size_t before = Path::component_count();
  for (const PathString& text :
       {native_text("a/b/"), native_text("a//b"), native_text("a/./b"),
        native_text("a/b/."), native_text("a/b/unused/..")}) {
    EXPECT_EQ(Path::intern(text), file);
    EXPECT_EQ(Path::find(text), file);
    EXPECT_EQ(Path::longest_prefix(text), file);
  }
  EXPECT_EQ(Path::component_count(), before);
  EXPECT_EQ(file / ".", file);
  EXPECT_EQ(file / "..", file.parent());
  EXPECT_EQ(Path::parse("./"), Path{});
  EXPECT_EQ(Path::parse("a/b/../"), file.parent());
}

TEST(Path, NormalizesBeforeInterningAndLookingUp) {
  const Path base = "base";
  EXPECT_EQ(base / "child/.", base / "child");
  EXPECT_EQ(base / "child/..", base);
  EXPECT_EQ(base / "../sibling", Path("sibling"));
  EXPECT_EQ(Path::find(native_text("base/child/..")), base);
  EXPECT_EQ(Path::parse("child/.."), Path{});
  EXPECT_EQ(Path::parse("base/unused/../child"), base / "child");
  EXPECT_FALSE(Path::find(native_text("base/unused")));
  EXPECT_FALSE(Path::parse("base/../../outside"));
  EXPECT_THROW((void)(base / "../../outside"), std::invalid_argument);
}

TEST(Path, JoinsMatchLexicallyNormalInsideTheTree) {
  const std::vector<std::filesystem::path> bases{"", "a", "a/b", u8"\u732b/b"};
  const std::vector<std::filesystem::path> suffixes{"",
                                                    ".",
                                                    "..",
                                                    "../..",
                                                    "../../outside",
                                                    "c",
                                                    "./c//d/",
                                                    "c/.",
                                                    "c/..",
                                                    "c/../d",
                                                    "../c",
                                                    "a..b",
                                                    "c\\d",
                                                    u8"\u8cc7\u6599/file"};
  for (const std::filesystem::path& base : bases) {
    SCOPED_TRACE(base.native());
    const Path parent = base.native();
    for (const std::filesystem::path& suffix : suffixes) {
      SCOPED_TRACE(suffix.native());
      const std::filesystem::path joined = base / suffix;
      std::filesystem::path expected = joined.lexically_normal();
      if (!expected.empty() && *expected.begin() == "..") {
        EXPECT_THROW((void)(parent / suffix.native()), std::invalid_argument);
        EXPECT_THROW((void)Path(joined.native()), std::invalid_argument);
        continue;
      }
      // Path drops trailing separators and represents the root as empty.
      if (expected == "." || !expected.has_filename()) {
        expected = expected.parent_path();
      }
      const Path result = parent / suffix.native();
      EXPECT_EQ(result, Path(joined.native()));
      EXPECT_EQ(result.native(), preferred(expected));
      EXPECT_EQ(result.parent().native(), preferred(expected.parent_path()));
      EXPECT_EQ(result.filename(), expected.filename().native());
    }
  }
}

TEST(Path, RelativeToMatchesLexicallyRelativeForAncestors) {
  const std::vector<std::filesystem::path> paths{
      "",      "a",        "a/b",
      "a/b/c", "a/bb",     "a/c",
      "ab",    u8"\u732b", u8"\u732b/\u8cc7\u6599/file"};
  for (const std::filesystem::path& target : paths) {
    SCOPED_TRACE(target.native());
    const Path path = target.native();
    for (const std::filesystem::path& base : paths) {
      SCOPED_TRACE(base.native());
      const Path ancestor = base.native();
      const std::filesystem::path relative = target.lexically_relative(base);
      ASSERT_FALSE(relative.empty());
      if (*relative.begin() == "..") {
        EXPECT_FALSE(path.is_within(ancestor));
        EXPECT_THROW((void)path.relative_to(ancestor), std::invalid_argument);
        continue;
      }
      ASSERT_TRUE(path.is_within(ancestor));
      const Path suffix = path.relative_to(ancestor);
      if (target == base) {
        EXPECT_EQ(relative, ".");
        EXPECT_TRUE(suffix.empty());
      } else {
        EXPECT_EQ(suffix.native(), preferred(relative));
      }
      EXPECT_EQ(ancestor / suffix, path);
    }
  }
}

TEST(Path, RelativeToRetainsTheSuffix) {
  const Path base = "base";
  EXPECT_EQ((base / "a/b/").relative_to(base), Path("a/b"));
  EXPECT_TRUE(base.relative_to(base).empty());
  EXPECT_THROW((void)base.relative_to(base / "other"), std::invalid_argument);
}

TEST(Path, NativeCodeUnitsRoundTrip) {
  for (const std::filesystem::path& input : std::vector<std::filesystem::path>{
           u8"資料/東京/😀.cpp", u8"café/e\u0301", u8"資料/東京"}) {
    const Path path = input.native();
    EXPECT_EQ(path.native(), preferred(input));
    EXPECT_EQ(path.filename(), input.filename().native());
    EXPECT_EQ(Path::find(input), path);
    EXPECT_EQ(Path::intern(path.native()), path);
  }
  EXPECT_NE(Path::intern(native_text(u8"é")),
            Path::intern(native_text(u8"e\u0301")));
#ifdef _WIN32
  EXPECT_EQ(Path::intern(L"資料\\東京\\😀.cpp"),
            Path::intern(native_text(u8"資料/東京/😀.cpp")));
#else
  EXPECT_EQ(Path::intern("a/\xff\\b").native(), "a/\xff\\b");
#endif
}

TEST(Path, IndependentConstructionsShareIdentity) {
  std::map<Path, int> ordered;
  std::unordered_map<Path, int> hashed;
  for (const Path& path : {Path("dir/file"), Path("dir") / "file"}) {
    ++ordered[path];
    ++hashed[path];
  }
  EXPECT_EQ(ordered.size(), 1U);
  EXPECT_EQ(hashed.size(), 1U);
}

TEST(Path, OrderMatchesCanonicalRelativeFilesystemPaths) {
  const std::vector<std::filesystem::path> paths{
      "", "a", "a/b", "a/b/c", "a/bb", "a/c", "a.txt", "z", u8"猫"};
  for (const std::filesystem::path& a : paths) {
    for (const std::filesystem::path& b : paths) {
      EXPECT_EQ(std::less<Path>{}(a.native(), b.native()), a < b);
    }
  }
}

TEST(Path, HandlesAndDescendantsKeepSegmentsAlive) {
  const std::size_t before = Path::component_count();
  const PathString directory = native_text("reference-test/dir");
  const PathString filename = native_text("reference-test/dir/file");
  {
    Path owner = filename;
    Path copy = owner;
    Path moved = std::move(owner);
    copy = Path{};
    EXPECT_EQ(Path::find(filename), moved);
    EXPECT_EQ(Path::find(directory), moved.parent());
    EXPECT_EQ(Path::component_count(), before + 3);
    Path sibling = moved.parent() / "sibling";
    moved = sibling;
    EXPECT_FALSE(Path::find(filename));
    EXPECT_EQ(Path::find(directory), sibling.parent());
    EXPECT_EQ(Path::component_count(), before + 3);
  }
  EXPECT_FALSE(Path::find(directory));
  EXPECT_EQ(Path::component_count(), before);
}

TEST(Path, FailedJoinReleasesPartiallyInternedComponents) {
  const Path base = "failed-join";
  const std::size_t before = Path::component_count();
  const PathString invalid = native_text("temporary/") + PathString(65536, 'x');
  EXPECT_THROW((void)(base / invalid), std::length_error);
  EXPECT_EQ(Path::component_count(), before);
}

TEST(Path, LookupCanRaceWithLastRelease) {
  const Path parent = "racing";
  const PathString child = native_text("child");
  const PathString full = native_text("racing/child");
  const PathString missing = native_text("racing/child/missing");
  const std::size_t before = Path::component_count();
  std::barrier start(4);
  {
    std::vector<std::jthread> threads;
    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&] {
        start.arrive_and_wait();
        for (int j = 0; j < 2000; ++j) {
          if (const std::optional<Path> existing = Path::find(full)) {
            EXPECT_EQ(*existing, Path::intern(parent, child));
          }
          const Path path = Path::intern(parent, child);
          EXPECT_EQ(Path::find(parent, child), path);
          EXPECT_FALSE(Path::find(missing));
        }
      });
    }
  }
  EXPECT_FALSE(Path::find(full));
  EXPECT_EQ(Path::component_count(), before);
}

TEST(Path, OneIdentityAcrossConcurrentFirstInsertions) {
  std::array<Path, 8> results;
  std::barrier start(static_cast<std::ptrdiff_t>(results.size()));
  {
    std::vector<std::jthread> workers;
    workers.reserve(results.size());
    for (Path& result : results) {
      workers.emplace_back([&] {
        start.arrive_and_wait();
        result = Path::intern(native_text(u8"共同/😀.txt"));
      });
    }
  }
  for (const Path& path : results) {
    EXPECT_EQ(path, results.front());
  }
}

}  // namespace
}  // namespace makebelieve
