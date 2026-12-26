// SPDX-License-Identifier: MIT
#include "cacherestorer.hpp"

#include "directorytreeutil.hpp"
#include "inmemorydirectorytree.hpp"
#include "inputstamper.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace makebelieve {
namespace {

using Kind = BuildCache::Input::Kind;

class CacheRestorerTest : public ::testing::Test {
 protected:
  std::filesystem::path directory =
      std::filesystem::temp_directory_path() /
      ("makebelieve-cacherestorer-" +
       std::string(
           ::testing::UnitTest::GetInstance()->current_test_info()->name()));

  // When every build here was.
  std::chrono::file_clock::time_point built =
      std::chrono::file_clock::time_point(std::chrono::hours(1));

  InMemoryDirectoryTree source;
  InMemoryDirectoryTree outputs;
  InputStamper stamper{source, outputs};
  std::optional<BuildCache> cache;

  // The rules in force: those of every output stored, unless a test changes
  // them.
  std::unordered_map<Path, Command> commands;

  void SetUp() override {
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    cache.emplace(directory);
  }

  void TearDown() override {
    cache.reset();
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
  }

  // Records that @a output was built as @a bytes from @a inputs.
  void store(const Path& output,
             std::string_view bytes,
             const std::vector<BuildCache::Input>& inputs) {
    const Command command{.output = output, .text = "build"};
    commands[output] = command;
    cache->store(command, bytes, built, inputs);
  }

  // Records that the directory output `dist` was built from `input.txt`,
  // holding `sub/a.js`, last written @a before that build.
  void store_dist(std::chrono::seconds before = std::chrono::seconds(60)) {
    const Command command{
        .output = "dist", .text = "build", .directory_output = true};
    commands["dist"] = command;
    const std::string bytes = "content";
    const std::shared_ptr<const OpenedFile> file =
        DirectoryTreeUtil::memory_file(
            std::make_shared<const std::string>(bytes), {});
    const std::vector<BuildCache::Entry> entries{
        {.path = "sub"},
        {.path = "sub/a.js",
         .hash = BuildCache::hash(bytes),
         .mtime = built,
         .written = built - before,
         .written_size = static_cast<std::int64_t>(bytes.size())}};
    const std::vector<const OpenedFile*> contents{nullptr, file.get()};
    cache->store_directory(command, entries, contents, built,
                           std::vector{stamp("input.txt")});
  }

  // What @a input is stamped as now.
  [[nodiscard]] BuildCache::Input stamp(const Input& input) const {
    return stamper.stamp(input).value();
  }

  // The stamp of having read @a output while it held @a bytes.
  static BuildCache::Input read_output(const Path& output,
                                       std::string_view bytes) {
    return {.path = as_input(output),
            .kind = Kind::output,
            .hash = BuildCache::hash(bytes)};
  }

  // Whether the build of @a output holds, to a restorer asked nothing else.
  [[nodiscard]] bool holds(const Path& output) const {
    const std::vector<BuildCache::Record> records = cache->records();
    return CacheRestorer(*cache, stamper, records, commands).restore(output) !=
           nullptr;
  }

  static std::string read_all(const OpenedFile& file) {
    return DirectoryTreeUtil::wait_read(file.read(0, 1024)).value();
  }
};

TEST_F(CacheRestorerTest, OpensWhatABuildThatHoldsLeft) {
  source.write_file("input.txt", "v1");
  store("a.txt", "bytes", {stamp("input.txt")});

  const std::vector<BuildCache::Record> records = cache->records();
  CacheRestorer restorer(*cache, stamper, records, commands);
  const CacheRestorer::Restored* const restored = restorer.restore("a.txt");
  ASSERT_NE(restored, nullptr);
  const auto& [file, served] = std::get<CacheRestorer::File>(*restored);
  EXPECT_EQ(read_all(*file), "bytes");
  EXPECT_EQ(served.size, 5U);
  EXPECT_EQ(served.mtime, built);
  EXPECT_EQ(restorer.restore("a.txt"), restored);
  EXPECT_EQ(restorer.restore("unrecorded.txt"), nullptr);
}

TEST_F(CacheRestorerTest, AChangedOrRemovedRuleDoesNotHold) {
  store("a.txt", "bytes", {});
  EXPECT_TRUE(holds("a.txt"));
  commands["a.txt"].text = "build differently";
  EXPECT_FALSE(holds("a.txt"));
  commands.clear();
  EXPECT_FALSE(holds("a.txt"));
}

TEST_F(CacheRestorerTest, AChangeToASourcePathReadDoesNotHold) {
  source.write_file("input.txt", "v1");
  source.make_directory("dir");
  store("file.txt", "1", {stamp("input.txt")});
  store("listing.txt", "2", {stamp({"dir", true})});
  store("missing.txt", "3", {stamp("none.txt")});
  EXPECT_TRUE(holds("file.txt"));
  EXPECT_TRUE(holds("listing.txt"));
  EXPECT_TRUE(holds("missing.txt"));

  source.write_file("input.txt", "longer");
  source.write_file("dir/new.txt", "");
  source.write_file("none.txt", "");
  EXPECT_FALSE(holds("file.txt"));
  EXPECT_FALSE(holds("listing.txt"));
  EXPECT_FALSE(holds("missing.txt"));
}

TEST_F(CacheRestorerTest, HoldsOnlyIfEveryOutputReadDoes) {
  source.write_file("input.txt", "v1");
  store("a.txt", "a", {stamp("input.txt")});
  store("b.txt", "b", {read_output("a.txt", "a")});
  store("c.txt", "c", {read_output("b.txt", "b")});
  // What it read is not what the output's record holds.
  store("other.txt", "d", {read_output("a.txt", "before")});
  EXPECT_TRUE(holds("c.txt"));
  EXPECT_FALSE(holds("other.txt"));

  source.write_file("input.txt", "longer");
  EXPECT_FALSE(holds("c.txt"));
}

TEST_F(CacheRestorerTest, OutputsOnACycleDoNotHold) {
  store("a.txt", "a", {read_output("b.txt", "b")});
  store("b.txt", "b", {read_output("a.txt", "a")});
  EXPECT_FALSE(holds("a.txt"));
  EXPECT_FALSE(holds("b.txt"));
}

TEST_F(CacheRestorerTest, MissingContentDoesNotHold) {
  store("a.txt", "bytes", {});
  for (const auto& entry :
       std::filesystem::recursive_directory_iterator(directory / "objects")) {
    if (entry.is_regular_file()) {
      std::filesystem::remove(entry.path());
      break;
    }
  }
  EXPECT_FALSE(holds("a.txt"));
}

// Nothing is served in a directory output before it is restored, so what was
// read in one is checked against its record.
TEST_F(CacheRestorerTest, ChecksWhatWasReadInADirectoryOutput) {
  source.write_file("input.txt", "v1");
  store_dist();
  const std::vector<TreeEntry> entries{
      {.path = "dist/sub/a.js", .info = FileInfo{}}};
  store("same.txt", "1",
        {read_output("dist/sub/a.js", "content"),
         {.path = "@/dist/sub", .kind = Kind::directory},
         {.path = "@/dist/sub",
          .kind = Kind::listing,
          .hash = BuildCache::hash_entries(entries)},
         {.path = "@/dist/none", .kind = Kind::missing}});
  store("content.txt", "2", {read_output("dist/sub/a.js", "before")});
  store("listing.txt", "3",
        {{.path = "@/dist/sub",
          .kind = Kind::listing,
          .hash = BuildCache::hash_entries({})}});
  store("appeared.txt", "4", {{.path = "@/dist/sub", .kind = Kind::missing}});
  EXPECT_TRUE(holds("dist"));
  EXPECT_TRUE(holds("same.txt"));
  EXPECT_FALSE(holds("content.txt"));
  EXPECT_FALSE(holds("listing.txt"));
  EXPECT_FALSE(holds("appeared.txt"));

  source.write_file("input.txt", "longer");
  EXPECT_FALSE(holds("same.txt"));
}

TEST_F(CacheRestorerTest, GivesABaselineOnlyForAStaleDirectoryOutput) {
  source.write_file("input.txt", "v1");
  store_dist();
  store("a.txt", "a", {stamp("input.txt")});
  const std::vector<BuildCache::Record> records = cache->records();
  EXPECT_FALSE(CacheRestorer(*cache, stamper, records, commands)
                   .baseline("dist")
                   .has_value());

  source.write_file("input.txt", "longer");
  CacheRestorer restorer(*cache, stamper, records, commands);
  const std::optional<DirectorySnapshot> baseline = restorer.baseline("dist");
  ASSERT_TRUE(baseline.has_value());
  EXPECT_TRUE(baseline->directories.contains("dist/sub"));
  ASSERT_TRUE(baseline->files.contains("dist/sub/a.js"));
  const DirectorySnapshot::File& file = baseline->files.at("dist/sub/a.js");
  EXPECT_EQ(read_all(*file.file), "content");
  EXPECT_EQ(file.served.mtime, built);
  EXPECT_FALSE(file.racy);
  EXPECT_FALSE(restorer.baseline("a.txt").has_value());

  // Its rule went, or now makes it a file.
  commands["dist"].directory_output = false;
  EXPECT_FALSE(CacheRestorer(*cache, stamper, records, commands)
                   .baseline("dist")
                   .has_value());
  commands.erase("dist");
  EXPECT_FALSE(CacheRestorer(*cache, stamper, records, commands)
                   .baseline("dist")
                   .has_value());
}

TEST_F(CacheRestorerTest, AFileWrittenJustBeforeItWasCopiedIsRacy) {
  source.write_file("input.txt", "v1");
  store_dist(std::chrono::seconds(1));
  const std::vector<BuildCache::Record> records = cache->records();
  CacheRestorer restorer(*cache, stamper, records, commands);
  const CacheRestorer::Restored* const restored = restorer.restore("dist");
  ASSERT_NE(restored, nullptr);
  EXPECT_TRUE(
      std::get<DirectorySnapshot>(*restored).files.at("dist/sub/a.js").racy);
}

}  // namespace
}  // namespace makebelieve
