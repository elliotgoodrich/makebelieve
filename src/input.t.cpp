// SPDX-License-Identifier: MIT
#include "input.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

using makebelieve::Input;
using makebelieve::Seen;

namespace {

Seen file(std::uint64_t size) {
  return Seen{.kind = Seen::Kind::file,
              .mtime = std::chrono::file_clock::time_point(
                  std::chrono::file_clock::duration(1)),
              .size = size};
}

// What merging @a inputs, all of one path, says was seen there.
std::optional<Seen> merged(std::vector<Input> inputs) {
  makebelieve::merge_inputs(inputs);
  EXPECT_EQ(inputs.size(), 1U);
  return inputs.front().seen;
}

TEST(MergeInputs, KeepsWhatWasSeenIfItIsKnownAtAll) {
  EXPECT_EQ(merged({Input("a", false, file(1)), Input("a", true)}), file(1));
  EXPECT_EQ(merged({Input("a", true), Input("a", false, file(1))}), file(1));
  EXPECT_EQ(merged({Input("a"), Input("a", true)}), std::nullopt);
}

TEST(MergeInputs, KeepsWhatWasSeenAlikeEachTime) {
  EXPECT_EQ(merged({Input("a", false, file(1)), Input("a", false, file(1))}),
            file(1));
}

// Something being there says less than what it was, and agrees with either.
TEST(MergeInputs, PrefersWhatWasThereToThatSomethingWas) {
  const Seen present{.kind = Seen::Kind::present};
  const Seen missing{.kind = Seen::Kind::missing};
  const Seen directory{.kind = Seen::Kind::directory};
  const Seen changed{.kind = Seen::Kind::changed};
  for (const Seen& other : {file(1), directory, present, changed}) {
    EXPECT_EQ(Seen::both(present, other), other);
    EXPECT_EQ(Seen::both(other, present), other);
  }
  EXPECT_EQ(Seen::both(present, missing), changed);
  EXPECT_EQ(Seen::both(missing, present), changed);
}

// Even if it was last seen as it was first.
TEST(MergeInputs, SaysAPathSeenDifferentlyChanged) {
  const Seen changed{.kind = Seen::Kind::changed};
  EXPECT_EQ(merged({Input("a", false, file(1)), Input("a", false, file(2))}),
            changed);
  EXPECT_EQ(merged({Input("a", false, file(1)), Input("a", false, file(2)),
                    Input("a", false, file(1))}),
            changed);
  EXPECT_EQ(merged({Input("a", false, Seen{.kind = Seen::Kind::missing}),
                    Input("a", false, file(1))}),
            changed);
}

}  // namespace
