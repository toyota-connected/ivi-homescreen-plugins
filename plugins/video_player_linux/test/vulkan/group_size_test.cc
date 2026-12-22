// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#include "group_size.h"

#include <gtest/gtest.h>

namespace {

using video_player_linux::ChooseGroupSize;
using video_player_linux::GroupLimits;
using video_player_linux::ParseGroupSize;

constexpr GroupLimits kRoomy{1024, 1024, 1024};

TEST(GroupSize, ParsesWidthByHeight) {
  const auto g = ParseGroupSize("16x4");
  ASSERT_TRUE(g.has_value());
  EXPECT_EQ(g->x, 16U);
  EXPECT_EQ(g->y, 4U);
  for (const char* bad : {"", "16", "16x", "x4", "0x8", "8x0", "16x4x2",
                          "16x4 ", "-1x8", "2000x1"}) {
    EXPECT_FALSE(ParseGroupSize(bad).has_value()) << bad;
  }
}

TEST(GroupSize, TakesTheMeasuredSize) {
  const auto vsi = ChooseGroupSize(0x10002, "VeriSilicon", kRoomy, nullptr);
  EXPECT_EQ(vsi.x, 8U);
  EXPECT_EQ(vsi.y, 8U);
  const auto v3d = ChooseGroupSize(0x14e4, "V3D 4.2.14.0", kRoomy, nullptr);
  EXPECT_EQ(v3d.x, 16U);
  EXPECT_EQ(v3d.y, 16U);
  const auto v3d7 = ChooseGroupSize(0x14e4, "V3D 7.1.7.0", kRoomy, nullptr);
  EXPECT_EQ(v3d7.x, 16U);
  EXPECT_EQ(v3d7.y, 16U);
}

TEST(GroupSize, Takes8x8ForOtherGpus) {
  for (const auto& [vendor, name] :
       {std::pair{0x14e4U, "V3D 3.3.0.0"}, std::pair{0x1002U, "AMD"}}) {
    const auto g = ChooseGroupSize(vendor, name, kRoomy, nullptr);
    EXPECT_EQ(g.x, 8U) << name;
    EXPECT_EQ(g.y, 8U) << name;
  }
}

TEST(GroupSize, TakesTheEnvironmentFirst) {
  const auto g = ChooseGroupSize(0x14e4, "V3D 4.2", kRoomy, "4x2");
  EXPECT_EQ(g.x, 4U);
  EXPECT_EQ(g.y, 2U);
  // Unreadable: as if not set.
  EXPECT_EQ(ChooseGroupSize(0x14e4, "V3D 4.2", kRoomy, "big").x, 16U);
}

TEST(GroupSize, ReadsOnlyPlainSizes) {
  const auto g = video_player_linux::ParseGroupSize("32x8");
  ASSERT_TRUE(g.has_value());
  EXPECT_EQ(g->x, 32U);
  EXPECT_EQ(g->y, 8U);
  EXPECT_TRUE(video_player_linux::ParseGroupSize("1024x1").has_value());
  for (const char* text :
       {"", "x", "8", "8x", "x8", "8x8x8", "8x8 ", " 8x8", "+8x8", "-8x8",
        "8x-8", "0x8", "8x0", "1025x1", "0x10x8", "8X8", "8.0x8",
        // Wraps to 8 when read as a 32-bit number.
        "4294967304x8", "-4294967288x8", "99999999999999999999x8"}) {
    EXPECT_FALSE(video_player_linux::ParseGroupSize(text).has_value()) << text;
  }
}

// Nothing past what the device allows, wherever the size comes from.
TEST(GroupSize, StaysWithinTheDevicesLimits) {
  constexpr GroupLimits kSmall{128, 128, 128};
  const auto table = ChooseGroupSize(0x14e4, "V3D 4.2", kSmall, nullptr);
  EXPECT_EQ(table.x * table.y, 64U);
  const auto env = ChooseGroupSize(0x10002, "VeriSilicon", kSmall, "16x16");
  EXPECT_EQ(env.x * env.y, 64U);
  // Too tall for the device: the default instead.
  const auto tall = ChooseGroupSize(0x1002, "AMD", {1024, 1024, 4}, "2x16");
  EXPECT_EQ(tall.x, 8U);
  EXPECT_EQ(tall.y, 8U);
}

}  // namespace
