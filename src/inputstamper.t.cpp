// SPDX-License-Identifier: MIT
#include "inputstamper.hpp"

#include "inmemorydirectorytree.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <optional>
#include <string>

namespace makebelieve {
namespace {

using Kind = BuildCache::Input::Kind;

class InputStamperTest : public ::testing::Test {
 protected:
  InMemoryDirectoryTree source;
  InMemoryDirectoryTree outputs;
  InputStamper stamper{source, outputs};
};

TEST_F(InputStamperTest, StampsASourceFileByItsMtimeAndSize) {
  const std::chrono::file_clock::time_point mtime(std::chrono::seconds(7));
  source.write_file("a.txt", "four", mtime);
  EXPECT_EQ(stamper.stamp("a.txt"),
            (BuildCache::Input{.path = "a.txt",
                               .kind = Kind::file,
                               .mtime = BuildCache::raw_mtime(mtime),
                               .size = 4}));
}

// The same path in each tree is a different input, and only an output's is
// stamped by the hash given.
TEST_F(InputStamperTest, StampsAnOutputByItsHash) {
  outputs.write_file("a.txt", "four");
  const std::string hash = "abc";
  EXPECT_EQ(stamper.stamp("@/a.txt", &hash),
            (BuildCache::Input{
                .path = "@/a.txt", .kind = Kind::output, .hash = hash}));
  EXPECT_EQ(stamper.stamp("@/a.txt"), std::nullopt);
  EXPECT_EQ(stamper.stamp("a.txt", &hash),
            (BuildCache::Input{.path = "a.txt", .kind = Kind::missing}));
}

TEST_F(InputStamperTest, StampsADirectoryByItsEntriesOnlyIfListed) {
  source.make_directory("dir");
  outputs.make_directory("dir");
  for (const Path& path : {Path("dir"), Path("@/dir")}) {
    InMemoryDirectoryTree& tree = path == "dir" ? source : outputs;
    const std::optional<BuildCache::Input> looked = stamper.stamp(path);
    const std::optional<BuildCache::Input> listed = stamper.stamp({path, true});
    EXPECT_EQ(looked,
              (BuildCache::Input{.path = path, .kind = Kind::directory}));
    ASSERT_TRUE(listed.has_value());
    EXPECT_EQ(listed->kind, Kind::listing);
    EXPECT_EQ(InputStamper::input_of(*looked), Input(path));
    EXPECT_EQ(InputStamper::input_of(*listed), Input(path, true));

    tree.write_file("dir/new.txt", "");
    EXPECT_EQ(stamper.stamp(path), looked);
    EXPECT_NE(stamper.stamp({path, true}), listed);
  }
}

TEST_F(InputStamperTest, StampsNothingBeingThere) {
  for (const Path& path : {Path("none"), Path("@/none")}) {
    for (const bool listed : {false, true}) {
      EXPECT_EQ(stamper.stamp({path, listed}),
                (BuildCache::Input{.path = path, .kind = Kind::missing}));
    }
  }
}

}  // namespace
}  // namespace makebelieve
