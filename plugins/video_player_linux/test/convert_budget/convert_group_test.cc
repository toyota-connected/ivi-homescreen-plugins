// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#include "convert_group.h"

#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

namespace {

using video_player_linux::ConvertBudget;
using video_player_linux::ConvertGroup;
using video_player_linux::FrameSize;

constexpr FrameSize kFull{1920, 1080};
constexpr FrameSize kHalf{960, 540};
constexpr ConvertBudget kImx{220, "test"};
constexpr int64_t kFrame = 33;

// Every video of |ids| draws a frame each 33 ms from |from| to |to|; the sizes
// the last round was drawn at.
std::vector<FrameSize> Play(ConvertGroup& group,
                            const std::vector<int>& ids,
                            const int64_t from,
                            const int64_t to) {
  std::vector<FrameSize> sizes(ids.size());
  for (int64_t t = from; t < to; t += kFrame) {
    for (size_t i = 0; i < ids.size(); ++i) {
      sizes[i] = group.OnFrame(ids[i], 30, t);
    }
  }
  return sizes;
}

std::vector<int> JoinSix(ConvertGroup& group) {
  std::vector<int> ids;
  ids.reserve(6);
  for (int i = 0; i < 6; ++i) {
    ids.push_back(group.Join(kFull));
  }
  return ids;
}

TEST(ConvertGroup, ShrinksAtOnceAsVideosStart) {
  ConvertGroup group(kImx);
  const auto ids = JoinSix(group);
  EXPECT_EQ(group.OnFrame(ids[0], 30, 0), kFull);
  for (int i = 1; i < 5; ++i) {
    group.OnFrame(ids[static_cast<size_t>(i)], 30, 1);
  }
  EXPECT_EQ(group.OnFrame(ids[5], 30, 2), kHalf);
  EXPECT_EQ(group.OnFrame(ids[0], 30, 33), kHalf);
}

TEST(ConvertGroup, ReadyVideosThatDoNotPlayDoNotCount) {
  ConvertGroup group(kImx);
  const auto ids = JoinSix(group);
  EXPECT_EQ(Play(group, {ids[0]}, 0, 5000)[0], kFull);
}

TEST(ConvertGroup, GrowsBackOnceTheOthersStoppedForAWhile) {
  ConvertGroup group(kImx);
  const auto ids = JoinSix(group);
  Play(group, ids, 0, 5000);
  // The rest pause.  They count for one more second, then two pass.
  EXPECT_EQ(Play(group, {ids[0]}, 5000, 7900)[0], kHalf);
  EXPECT_EQ(Play(group, {ids[0]}, 7900, 8200)[0], kFull);
}

TEST(ConvertGroup, AShortGapChangesNothing) {
  ConvertGroup group(kImx);
  const auto ids = JoinSix(group);
  Play(group, ids, 0, 5000);
  // A loop or a seek: half a second without frames, over and over.
  int64_t t = 5000;
  for (int i = 0; i < 10; ++i) {
    for (const auto& size : Play(group, ids, t, t + 900)) {
      EXPECT_EQ(size, kHalf);
    }
    EXPECT_EQ(Play(group, {ids[0]}, t + 900, t + 1400)[0], kHalf);
    t += 1400;
  }
}

TEST(ConvertGroup, AVideoThatComesBackBeforeTheGrowthCancelsIt) {
  ConvertGroup group(kImx);
  const auto ids = JoinSix(group);
  Play(group, ids, 0, 5000);
  EXPECT_EQ(Play(group, {ids[0]}, 5000, 7000)[0], kHalf);
  for (const auto& size : Play(group, ids, 7000, 12000)) {
    EXPECT_EQ(size, kHalf);
  }
}

TEST(ConvertGroup, LeavingMakesRoom) {
  ConvertGroup group(kImx);
  const auto ids = JoinSix(group);
  Play(group, ids, 0, 5000);
  for (size_t i = 1; i < ids.size(); ++i) {
    group.Leave(ids[i], 5000);
  }
  EXPECT_EQ(Play(group, {ids[0]}, 5000, 6900)[0], kHalf);
  EXPECT_EQ(Play(group, {ids[0]}, 6900, 7100)[0], kFull);
  group.Leave(ids[1], 7100);  // twice is harmless
  EXPECT_EQ(group.OnFrame(ids[1], 30, 7100), (FrameSize{}));
}

TEST(ConvertGroup, ResumesAtTheSizeThatFitsNow) {
  ConvertGroup group(kImx);
  const auto ids = JoinSix(group);
  Play(group, ids, 0, 5000);
  // All pause for a minute, and one goes on alone: at full size at once.
  EXPECT_EQ(group.OnFrame(ids[2], 30, 65000), kFull);
}

TEST(ConvertGroup, ASlowStreamIsNotIdleBetweenFrames) {
  ConvertGroup group({80, "test"});
  const int slow = group.Join({7680, 4320});
  const int video = group.Join(kFull);
  // A frame every two seconds, beside a video that fits only without it.
  for (int64_t t = 0; t < 20000; t += 2000) {
    group.OnFrame(slow, 0.5, t);
    const auto size = Play(group, {video}, t, t + 2000)[0];
    if (t > 0) {
      EXPECT_LT(size.width, kFull.width) << t;
    }
  }
}

TEST(ConvertGroup, ManyThreads) {
  ConvertGroup group(kImx);
  std::atomic<int64_t> clock{0};
  std::vector<std::thread> threads;
  threads.reserve(8);
  for (int i = 0; i < 8; ++i) {
    threads.emplace_back([&] {
      for (int round = 0; round < 50; ++round) {
        const int id = group.Join(kFull);
        for (int frame = 0; frame < 20; ++frame) {
          const FrameSize size = group.OnFrame(id, 30, clock += 5);
          EXPECT_GE(size.width, kHalf.width);
          EXPECT_LE(size.width, kFull.width);
        }
        group.Leave(id, clock);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
}

}  // namespace
