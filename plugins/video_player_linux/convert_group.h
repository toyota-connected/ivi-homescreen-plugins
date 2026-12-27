// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

#include "convert_budget.h"

namespace video_player_linux {

// The videos of this process that share one GPU's conversion budget.  Each
// player asks before every frame what size to convert it at.
//
// A video counts while it draws frames, so one that is paused, ended or
// waiting for data makes room for the others without having to say so.
// Shrinking is immediate, since the GPU is behind; growing waits until
// nothing has changed for a while, so that sizes do not flicker.
//
// Any thread; times are monotonic milliseconds.
class ConvertGroup {
 public:
  // How long without a frame before a video no longer counts.
  static constexpr int64_t kIdleMs = 1000;
  // How long the videos stay the same before any of them grows.
  static constexpr int64_t kGrowMs = 2000;

  explicit ConvertGroup(const ConvertBudget budget) : budget_(budget) {}

  [[nodiscard]] const ConvertBudget& budget() const { return budget_; }

  int Join(const FrameSize size) {
    std::lock_guard lock(mutex_);
    const int id = next_id_++;
    members_[id].video.size = size;
    members_[id].current = size;
    return id;
  }

  void Leave(const int id, const int64_t now_ms) {
    std::lock_guard lock(mutex_);
    const auto it = members_.find(id);
    if (it == members_.end()) {
      return;
    }
    const bool counted = it->second.active;
    members_.erase(it);
    if (counted) {
      Fit(now_ms);
    }
  }

  // The size to convert the next frame of |id| at.  |fps| is the rate its
  // frames come at, 0 when unknown.
  FrameSize OnFrame(const int id, const double fps, const int64_t now_ms) {
    std::lock_guard lock(mutex_);
    const auto it = members_.find(id);
    if (it == members_.end()) {
      return {};
    }
    Member& self = it->second;
    // Its size from before a pause says nothing about now.  It may still be
    // marked active: with every video paused, none was there to see it idle.
    const bool starts = !self.active || now_ms - self.last_ms > IdleMs(self);
    bool changed = starts || self.video.fps != fps;
    self.active = true;
    self.video.fps = fps;
    self.last_ms = now_ms;
    for (auto& [other, member] : members_) {
      if (member.active && now_ms - member.last_ms > IdleMs(member)) {
        member.active = false;
        changed = true;
      }
    }
    if (starts) {
      self.current = self.video.size;
    }
    if (changed) {
      Fit(now_ms);
    } else if (grow_at_ms_ != 0 && now_ms >= grow_at_ms_) {
      grow_at_ms_ = 0;
      for (auto& [other, member] : members_) {
        if (member.active) {
          member.current = member.wanted;
        }
      }
    }
    return self.current;
  }

 private:
  struct Member {
    PlayingVideo video;
    FrameSize current;
    FrameSize wanted;
    int64_t last_ms{0};
    bool active{false};
  };

  // A slow stream, such as a camera at a frame every few seconds, is not idle
  // between two frames.
  static int64_t IdleMs(const Member& member) {
    const double fps = member.video.fps;
    return fps > 0.01 && fps < 3 ? static_cast<int64_t>(3000 / fps) : kIdleMs;
  }

  void Fit(const int64_t now_ms) {
    std::vector<PlayingVideo> videos;
    std::vector<Member*> active;
    for (auto& [id, member] : members_) {
      if (member.active) {
        videos.push_back(member.video);
        active.push_back(&member);
      }
    }
    const auto sizes = FitConvertSizes(videos, budget_);
    grow_at_ms_ = 0;
    for (size_t i = 0; i < active.size(); ++i) {
      Member& member = *active[i];
      member.wanted = sizes[i];
      // One video's sizes all have its shape, so the width tells.
      if (member.wanted.width < member.current.width) {
        member.current = member.wanted;
      } else if (!(member.wanted == member.current)) {
        grow_at_ms_ = now_ms + kGrowMs;
      }
    }
  }

  const ConvertBudget budget_;
  std::mutex mutex_;
  std::map<int, Member> members_;
  int next_id_{1};
  int64_t grow_at_ms_{0};  // 0: nothing is waiting to grow
};

}  // namespace video_player_linux
