// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#include "gl_frame_lease.h"

#include <gtest/gtest.h>

#include <atomic>
#include <memory>
#include <set>
#include <thread>
#include <vector>

namespace {

using video_player_linux::FrameSize;
using video_player_linux::GlFrameLease;
using Names = std::vector<uint32_t>;

// A frame as the engine holds it.
struct Taken {
  uint32_t name;
  size_t width;
  void (*release)(void*);
  void* context;
};

Taken Take(GlFrameLease& lease) {
  const auto* d = lease.Acquire();
  return {*static_cast<const uint32_t*>(d->handle), d->width,
          d->release_callback, d->release_context};
}

TEST(GlFrameLease, HandsOutWhatWasPublished) {
  const auto lease = std::make_shared<GlFrameLease>();
  EXPECT_EQ(lease->Acquire(), nullptr);
  lease->Publish(7, {1920, 1080});
  const auto* d = lease->Acquire();
  ASSERT_NE(d, nullptr);
  EXPECT_EQ(d->struct_size, sizeof(FlutterDesktopGpuSurfaceDescriptor));
  EXPECT_EQ(*static_cast<const uint32_t*>(d->handle), 7u);
  EXPECT_EQ(d->width, 1920u);
  EXPECT_EQ(d->height, 1080u);
  d->release_callback(d->release_context);
}

TEST(GlFrameLease, AReplacedTextureWaitsForTheEngine) {
  const auto lease = std::make_shared<GlFrameLease>();
  lease->Publish(7, {1920, 1080});
  const Taken a = Take(*lease);
  const Taken b = Take(*lease);  // the same one, for another frame
  lease->Publish(8, {960, 540});
  EXPECT_EQ(lease->TakeUnused(), Names{});
  const Taken c = Take(*lease);
  EXPECT_EQ(c.name, 8u);
  EXPECT_EQ(c.width, 960u);
  a.release(a.context);
  EXPECT_EQ(lease->TakeUnused(), Names{});
  b.release(b.context);
  EXPECT_EQ(lease->TakeUnused(), Names{7});
  EXPECT_EQ(lease->TakeUnused(), Names{});  // once
  c.release(c.context);
  EXPECT_EQ(lease->TakeUnused(), Names{});  // 8 is still shown
}

TEST(GlFrameLease, PublishingTheSameTextureRetiresNothing) {
  const auto lease = std::make_shared<GlFrameLease>();
  lease->Publish(7, {1920, 1080});
  lease->Publish(7, {1920, 1080});
  EXPECT_EQ(lease->TakeUnused(), Names{});
  EXPECT_EQ(lease->Stop(), Names{7});
}

TEST(GlFrameLease, StopGivesNoMoreFramesAndListsEveryTexture) {
  const auto lease = std::make_shared<GlFrameLease>();
  lease->Publish(7, {1920, 1080});
  const Taken a = Take(*lease);
  lease->Publish(8, {960, 540});
  EXPECT_EQ(lease->Stop(), (Names{7, 8}));
  EXPECT_EQ(lease->Acquire(), nullptr);
  EXPECT_EQ(lease->Stop(), Names{});
  a.release(a.context);
}

TEST(GlFrameLease, AHeldFrameOutlivesThePlayer) {
  auto lease = std::make_shared<GlFrameLease>();
  const std::weak_ptr<GlFrameLease> gone = lease;
  lease->Publish(7, {1920, 1080});
  const Taken a = Take(*lease);
  lease.reset();
  EXPECT_FALSE(gone.expired());
  a.release(a.context);
  EXPECT_TRUE(gone.expired());
}

TEST(GlFrameLease, NoTextureIsFreedWhileHeld) {
  const auto lease = std::make_shared<GlFrameLease>();
  lease->Publish(1, {64, 64});
  std::atomic<bool> done{false};
  // The name being sampled, as the engine would.
  std::atomic<uint32_t> sampling{0};
  std::thread engine([&] {
    while (!done) {
      const Taken frame = Take(*lease);
      sampling = frame.name;
      std::this_thread::yield();
      sampling = 0;
      frame.release(frame.context);
    }
  });
  std::set<uint32_t> freed;
  for (uint32_t name = 2; name < 20000; ++name) {
    lease->Publish(name, {64, 64});
    for (const uint32_t unused : lease->TakeUnused()) {
      EXPECT_NE(sampling.load(), unused);
      EXPECT_TRUE(freed.insert(unused).second);
    }
  }
  done = true;
  engine.join();
  for (const uint32_t unused : lease->TakeUnused()) {
    freed.insert(unused);
  }
  EXPECT_EQ(freed.size(), 19998u);
}

}  // namespace
