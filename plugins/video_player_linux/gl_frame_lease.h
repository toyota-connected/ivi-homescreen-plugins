// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <flutter_texture_registrar.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "convert_budget.h"

namespace video_player_linux {

// Which GL texture the engine is to show, for a texture registered as
// kFlutterDesktopGpuSurfaceTypeGlTexture2DPerFrame, and which ones it still
// samples.  When the player goes on to a texture of another size, the last
// one may only be deleted once the engine has given back every frame it took
// of it.  Makes no GL calls itself.
//
// The player draws and publishes on a streaming thread; the engine takes and
// gives back frames on its raster thread.  Held by a shared_ptr: a frame the
// engine holds keeps it alive.
class GlFrameLease : public std::enable_shared_from_this<GlFrameLease> {
 public:
  // The engine shows texture |name| from its next frame on.  Drawn and
  // flushed by now.
  void Publish(const uint32_t name, const FrameSize size) {
    std::lock_guard lock(mutex_);
    if (name == name_) {
      return;
    }
    if (name_ != 0) {
      retired_.push_back(name_);
    }
    name_ = name;
    size_ = size;
  }

  // The engine gets no more frames.  Returns every texture that was
  // published and not yet handed out by TakeUnused.
  std::vector<uint32_t> Stop() {
    std::lock_guard lock(mutex_);
    std::vector<uint32_t> all = std::move(retired_);
    retired_.clear();
    if (name_ != 0) {
      all.push_back(name_);
    }
    name_ = 0;
    return all;
  }

  // The replaced textures the engine is done with, for the caller to delete.
  std::vector<uint32_t> TakeUnused() {
    std::lock_guard lock(mutex_);
    std::vector<uint32_t> unused;
    const auto in_use = [this](const uint32_t name) {
      return held_.count(name) != 0;
    };
    for (const uint32_t name : retired_) {
      if (!in_use(name)) {
        unused.push_back(name);
      }
    }
    retired_.erase(
        std::remove_if(retired_.begin(), retired_.end(),
                       [&](const uint32_t name) { return !in_use(name); }),
        retired_.end());
    return unused;
  }

  // The engine asks for the frame to show; null when there is none.  Valid
  // until the next call.
  const FlutterDesktopGpuSurfaceDescriptor* Acquire() {
    std::lock_guard lock(mutex_);
    if (name_ == 0) {
      return nullptr;
    }
    ++held_[name_];
    handed_name_ = name_;
    descriptor_ = {};
    descriptor_.struct_size = sizeof(descriptor_);
    descriptor_.handle = &handed_name_;
    descriptor_.width = descriptor_.visible_width = size_.width;
    descriptor_.height = descriptor_.visible_height = size_.height;
    descriptor_.format = kFlutterDesktopPixelFormatRGBA8888;
    descriptor_.release_context = new Held{shared_from_this(), name_};
    descriptor_.release_callback = [](void* context) {
      const std::unique_ptr<Held> held(static_cast<Held*>(context));
      held->lease->Release(held->name);
    };
    return &descriptor_;
  }

 private:
  struct Held {
    std::shared_ptr<GlFrameLease> lease;
    uint32_t name;
  };

  void Release(const uint32_t name) {
    std::lock_guard lock(mutex_);
    const auto it = held_.find(name);
    if (it != held_.end() && --it->second == 0) {
      held_.erase(it);
    }
  }

  std::mutex mutex_;
  uint32_t name_{0};  // 0: nothing to show
  FrameSize size_;
  std::vector<uint32_t> retired_;
  std::map<uint32_t, size_t> held_;  // frames the engine holds of each
  // What Acquire returned last.
  FlutterDesktopGpuSurfaceDescriptor descriptor_{};
  uint32_t handed_name_{0};
};

}  // namespace video_player_linux
