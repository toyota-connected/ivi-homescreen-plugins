// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#include "convert_budget.h"

#include <gtest/gtest.h>

#include <limits>
#include <vector>

namespace {

using video_player_linux::ChooseConvertBudget;
using video_player_linux::ConvertBudget;
using video_player_linux::FitConvertSizes;
using video_player_linux::FrameSize;
using video_player_linux::LoadOf;
using video_player_linux::ParseConvertRate;
using video_player_linux::PlayingVideo;

constexpr PlayingVideo k1080p{{1920, 1080}, 30};
constexpr PlayingVideo k720p{{1280, 720}, 30};
constexpr ConvertBudget kImx{220, "test"};

double Total(const std::vector<PlayingVideo>& videos,
             const std::vector<FrameSize>& sizes) {
  double load = 0;
  for (size_t i = 0; i < videos.size(); ++i) {
    load += LoadOf(videos[i], sizes[i]);
  }
  return load;
}

TEST(ConvertBudget, ParsesARate) {
  EXPECT_EQ(ParseConvertRate("220"), 220u);
  EXPECT_EQ(ParseConvertRate("0"), 0u);
  EXPECT_EQ(ParseConvertRate("100000"), 100000u);
  for (const char* bad : {"", " 220", "220 ", "220MP", "-1", "+5", "1.5",
                          "100001", "99999999999999999999", "off"}) {
    EXPECT_FALSE(ParseConvertRate(bad).has_value()) << bad;
  }
}

TEST(ConvertBudget, KnowsTheMeasuredGpu) {
  const auto known =
      ChooseConvertBudget("Vivante Corporation", "Vivante GC7000UL", nullptr);
  EXPECT_EQ(known.rate, 220u);
  EXPECT_EQ(ChooseConvertBudget("Broadcom", "V3D 7.1.7.0", nullptr).rate, 300u);
  EXPECT_EQ(ChooseConvertBudget("Broadcom", "V3D 4.2.14.0", nullptr).rate, 75u);
  EXPECT_EQ(ChooseConvertBudget("Mesa", "Mali-G52 r1 (Panfrost)", nullptr).rate,
            320u);
  // Nor were other Malis, or this one with Arm's driver.
  EXPECT_EQ(ChooseConvertBudget("Mesa", "Mali-G31 (Panfrost)", nullptr).rate,
            0u);
  EXPECT_EQ(ChooseConvertBudget("ARM", "Mali-G52", nullptr).rate, 0u);
  // Another Vivante GPU was not measured.
  EXPECT_EQ(
      ChooseConvertBudget("Vivante Corporation", "Vivante GC880", nullptr).rate,
      0u);
  EXPECT_EQ(ChooseConvertBudget("", "", nullptr).rate, 0u);
}

TEST(ConvertBudget, TheEnvironmentWins) {
  const auto rate = [](const char* env) {
    return ChooseConvertBudget("Vivante Corporation", "Vivante GC7000UL", env)
        .rate;
  };
  EXPECT_EQ(rate("400"), 400u);
  EXPECT_EQ(rate("0"), 0u);  // turns the limit off
  EXPECT_EQ(rate(""), 220u);
  EXPECT_EQ(rate("fast"), 220u);  // ignored
  EXPECT_EQ(ChooseConvertBudget("Broadcom", "V3D 7.1", "90").rate, 90u);
}

TEST(ConvertBudget, OneVideoKeepsItsSize) {
  EXPECT_EQ(FitConvertSizes({k1080p}, kImx)[0], (FrameSize{1920, 1080}));
}

TEST(ConvertBudget, SixVideosAsMeasured) {
  // 720p ran well as it is; 1080p needed 960x540 to keep the app smooth.
  for (const auto& size : FitConvertSizes(std::vector(6, k720p), kImx)) {
    EXPECT_EQ(size, (FrameSize{1280, 720}));
  }
  for (const auto& size : FitConvertSizes(std::vector(6, k1080p), kImx)) {
    EXPECT_EQ(size, (FrameSize{960, 540}));
  }
}

TEST(ConvertBudget, OnARaspberryPi5) {
  const auto pi5 = ChooseConvertBudget("Broadcom", "V3D 7.1.7.0", nullptr);
  const auto size_of = [&](const size_t count, const PlayingVideo& video) {
    return FitConvertSizes(std::vector(count, video), pi5)[0];
  };
  EXPECT_EQ(size_of(3, k1080p), (FrameSize{1920, 1080}));
  EXPECT_EQ(size_of(4, k1080p), (FrameSize{1440, 810}));
  EXPECT_EQ(size_of(6, k1080p), (FrameSize{1280, 720}));
  EXPECT_EQ(size_of(6, k720p), (FrameSize{1280, 720}));
  EXPECT_EQ(size_of(1, {{3840, 2160}, 30}), (FrameSize{2880, 1620}));
}

TEST(ConvertBudget, OnARaspberryPi4) {
  const auto pi4 = ChooseConvertBudget("Broadcom", "V3D 4.2.14.0", nullptr);
  const auto size_of = [&](const size_t count, const PlayingVideo& video) {
    return FitConvertSizes(std::vector(count, video), pi4)[0];
  };
  EXPECT_EQ(size_of(1, k1080p), (FrameSize{1440, 810}));
  EXPECT_EQ(size_of(2, k1080p), (FrameSize{960, 540}));
  EXPECT_EQ(size_of(2, k720p), (FrameSize{1280, 720}));
  // Over the limit even at half size, the smallest there is.
  EXPECT_EQ(size_of(3, k1080p), (FrameSize{960, 540}));
}

TEST(ConvertBudget, OnAnRk3566) {
  const auto rk3566 =
      ChooseConvertBudget("Mesa", "Mali-G52 r1 (Panfrost)", nullptr);
  const auto size_of = [&](const size_t count, const PlayingVideo& video) {
    return FitConvertSizes(std::vector(count, video), rk3566)[0];
  };
  EXPECT_EQ(size_of(4, k1080p), (FrameSize{1920, 1080}));
  EXPECT_EQ(size_of(6, k1080p), (FrameSize{1440, 810}));
  EXPECT_EQ(size_of(6, k720p), (FrameSize{1280, 720}));
}

TEST(ConvertBudget, OneLargerThanTheRestShrinksToTheirSize) {
  const auto sizes =
      FitConvertSizes({k1080p, k720p, k720p, k720p, k720p, k720p}, kImx);
  for (const auto& size : sizes) {
    EXPECT_EQ(size, (FrameSize{1280, 720}));
  }
}

TEST(ConvertBudget, NoLimitChangesNothing) {
  const std::vector videos(20, k1080p);
  for (const auto& size : FitConvertSizes(videos, ConvertBudget{})) {
    EXPECT_EQ(size, (FrameSize{1920, 1080}));
  }
}

TEST(ConvertBudget, TheLargestShrinkFirst) {
  constexpr PlayingVideo small{{640, 360}, 30};
  const std::vector videos{small, k1080p, k1080p, small, k1080p};
  const auto sizes = FitConvertSizes(videos, kImx);
  EXPECT_EQ(sizes[0], (FrameSize{640, 360}));
  EXPECT_EQ(sizes[3], (FrameSize{640, 360}));
  EXPECT_LT(sizes[1].height, 1080u);
  EXPECT_EQ(sizes[1], sizes[2]);
  EXPECT_EQ(sizes[1], sizes[4]);
  EXPECT_LE(Total(videos, sizes), kImx.rate);
}

TEST(ConvertBudget, StopsAtHalf) {
  const std::vector videos(30, k1080p);
  const auto sizes = FitConvertSizes(videos, kImx);
  for (const auto& size : sizes) {
    EXPECT_EQ(size, (FrameSize{960, 540}));
  }
  EXPECT_GT(Total(videos, sizes), kImx.rate);
}

TEST(ConvertBudget, FrameRateCounts) {
  constexpr PlayingVideo fast{{1920, 1080}, 60};
  EXPECT_DOUBLE_EQ(LoadOf(fast, fast.size), 2 * LoadOf(k1080p, k1080p.size));
  // An unknown rate counts as 30.
  for (const double fps :
       {0.0, -5.0, 1e9, std::numeric_limits<double>::infinity(),
        std::numeric_limits<double>::quiet_NaN()}) {
    EXPECT_DOUBLE_EQ(LoadOf({{1920, 1080}, fps}, {1920, 1080}),
                     LoadOf(k1080p, k1080p.size))
        << fps;
  }
}

TEST(ConvertBudget, OddAndTinySizes) {
  constexpr ConvertBudget tight{1, "test"};
  const auto sizes = FitConvertSizes(
      {{{1919, 1079}, 30}, {{1, 1}, 30}, {{3, 4001}, 30}}, tight);
  EXPECT_EQ(sizes[0], (FrameSize{958, 538}));
  EXPECT_EQ(sizes[1], (FrameSize{1, 1}));
  EXPECT_EQ(sizes[2], (FrameSize{2, 2000}));
  EXPECT_TRUE(FitConvertSizes({}, kImx).empty());
  // As large as the type holds: no overflow, and it ends.
  constexpr uint32_t kMax = std::numeric_limits<uint32_t>::max();
  EXPECT_EQ(FitConvertSizes({{{kMax, kMax}, 30}}, kImx)[0].width, kMax / 2 - 1);
}

}  // namespace
