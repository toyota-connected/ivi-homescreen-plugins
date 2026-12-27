// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace video_player_linux {

struct FrameSize {
  uint32_t width{};
  uint32_t height{};
};

inline bool operator==(const FrameSize& a, const FrameSize& b) {
  return a.width == b.width && a.height == b.height;
}

// A video that is playing.
struct PlayingVideo {
  FrameSize size;
  double fps{};  // 0 when the stream does not say
};

// How much converting a GPU may do before the app's own drawing suffers.
struct ConvertBudget {
  // Megapixels a second, counted as LoadOf() does.  0 is no limit.
  uint32_t rate{0};
  const char* why{"not measured for this GPU"};
};

// "220" and the like: megapixels a second, up to 100000, and nothing else.
inline std::optional<uint32_t> ParseConvertRate(const std::string_view text) {
  uint32_t value = 0;
  const char* const end = text.data() + text.size();
  const auto [stop, error] = std::from_chars(text.data(), end, value);
  if (error != std::errc() || stop != end || value > 100000) {
    return std::nullopt;
  }
  return value;
}

// The budget for a GPU, by its GL_VENDOR and the start of its GL_RENDERER;
// |env|, VIDEO_PLAYER_CONVERT_RATE, wins when it is a number.  Measured with
// H.264 videos at 30 fps and an app that draws every frame at 1280x720:
//   Vivante GC7000UL (i.MX 8M Plus), 6.4.11.p4, by load:
//     187 (six 1080p at 960x540):              app 59 fps
//     207 (six 720p):                          app 60 fps
//     216 (1080p at 1280x720 with five 720p):  app 59 fps
//     223 (1080p at 1440x810 with five 720p):  app 52 fps
//     259 (six 1080p at 1280x720):             app 35 fps
//     467 (six 1080p):                         app  5 fps, videos 21
//   V3D 7.1 (Raspberry Pi 5), Mesa 26.2.2, at 1280x1440, frames decoded in
//   software and uploaded, by load:
//     233 (three 1080p):                       app 59 fps
//     259 (six 1080p at 1280x720):             app 60 fps, GPU 60 % busy
//     303 (six 1080p at 1440x810):             app 59 fps, GPU 70 % busy
//     311 (four 1080p):                        app 56 fps
//     467 (six 1080p):                         app 42 fps
//     One 4K video is 311 as well: app 35 fps, and 48 at 2880x1620.
//   Mali-G52 r1 (RK3566, Radxa Zero 3), Mesa 25.0.7, from 45 seconds into a
//   run, by when the board is hot, by load:
//     259 (six 1080p at 1280x720):             app 59 fps, raster 4.9 ms
//     303 (six 1080p at 1440x810):             app 59 fps, raster 5.2 ms
//     311 (four 1080p):                        app 60 fps, raster 3.2 ms
//     467 (six 1080p):                         app 57 fps, raster 12.6 ms
//   V3D 4.2 (Raspberry Pi 4), Mesa 26.2.8, at 1280x1440, by load; where two
//   figures are given, runs came out one way or the other:
//      62 (two 1080p at 960x540):              app 60 fps
//      69 (two 720p):                          app 60 fps
//      78 (one 1080p):                         app 60 or 30 fps
//      86 (two 1080p at 1280x720):             app 60 fps
//      93 (three 1080p at 960x540):            app 60 or 45 fps
//     104 (three 720p):                        app 60 fps
//     138 (four 720p):                         app 39 fps
//     156 (two 1080p):                         app 16 fps
//   One 1080p frame takes so much of the GPU at once that the app misses its
//   own; hence less than what several smaller videos would allow.
// Unlisted GPUs have no limit.
inline ConvertBudget ChooseConvertBudget(const std::string_view gl_vendor,
                                         const std::string_view gl_renderer,
                                         const char* env) {
  if (env != nullptr && *env != '\0') {
    if (const auto rate = ParseConvertRate(env)) {
      return {*rate, "VIDEO_PLAYER_CONVERT_RATE"};
    }
  }
  struct Known {
    std::string_view vendor;
    std::string_view renderer;
    ConvertBudget budget;
  };
  static constexpr Known kKnown[] = {
      {"Vivante", "Vivante GC7000UL", {220, "measured for GC7000UL"}},
      {"Broadcom", "V3D 7.1", {300, "measured for V3D 7.1"}},
      {"Broadcom", "V3D 4.2", {75, "measured for V3D 4.2"}},
      {"Mesa", "Mali-G52 r1 (Panfrost)", {320, "measured for Mali-G52 r1"}},
  };
  for (const auto& known : kKnown) {
    if (gl_vendor.substr(0, known.vendor.size()) == known.vendor &&
        gl_renderer.substr(0, known.renderer.size()) == known.renderer) {
      return known.budget;
    }
  }
  return {};
}

// What converting |video| to |target| costs, in megapixels a second: the
// pixels written, and a quarter of those read.  The quarter fits the
// measurements above, where six 1080p videos shrunk to 1280x720 slowed the
// app more than six 720p ones.
inline double LoadOf(const PlayingVideo& video, const FrameSize& target) {
  // Streams that give no rate, or a nonsense one, count as 30 fps.
  const double fps =
      std::isfinite(video.fps) && video.fps > 0 && video.fps <= 1000 ? video.fps
                                                                     : 30.0;
  const auto pixels = [](const FrameSize& s) {
    return static_cast<double>(s.width) * static_cast<double>(s.height);
  };
  return (pixels(target) + pixels(video.size) / 4) * fps / 1e6;
}

// The size to convert each of |videos| at so that together they fit |budget|,
// in the same order.  The largest shrink first, and those of one size
// together, so equal videos look equal.  Steps are 3/4, 2/3 and 1/2 of the
// video's size: below half, a bilinear read skips pixels and fine detail
// shimmers.  Videos that do not fit even then stay at half.
inline std::vector<FrameSize> FitConvertSizes(
    const std::vector<PlayingVideo>& videos,
    const ConvertBudget& budget) {
  struct Step {
    uint64_t num;
    uint64_t den;
  };
  static constexpr std::array<Step, 4> kSteps = {
      {{1, 1}, {3, 4}, {2, 3}, {1, 2}}};
  // Even, as chroma is half size; never 0, and never more than it was.
  const auto scaled = [](const uint32_t length, const Step& step) {
    const uint64_t even = length * step.num / step.den / 2 * 2;
    return even == 0 ? std::min<uint32_t>(length, 2)
                     : static_cast<uint32_t>(even);
  };
  const auto area = [](const FrameSize& s) {
    return static_cast<uint64_t>(s.width) * s.height;
  };

  std::vector<FrameSize> sizes;
  sizes.reserve(videos.size());
  for (const auto& video : videos) {
    sizes.push_back(video.size);
  }
  if (budget.rate == 0) {
    return sizes;
  }

  std::vector<size_t> step(videos.size(), 0);
  // Every pass but the last moves a video down a step, so this ends.
  while (true) {
    double load = 0;
    uint64_t largest = 0;
    for (size_t i = 0; i < videos.size(); ++i) {
      load += LoadOf(videos[i], sizes[i]);
      if (step[i] + 1 < kSteps.size()) {
        largest = std::max(largest, area(sizes[i]));
      }
    }
    if (load <= budget.rate || largest == 0) {
      return sizes;
    }
    for (size_t i = 0; i < videos.size(); ++i) {
      if (step[i] + 1 < kSteps.size() && area(sizes[i]) == largest) {
        ++step[i];
        sizes[i] = {scaled(videos[i].size.width, kSteps[step[i]]),
                    scaled(videos[i].size.height, kSteps[step[i]])};
      }
    }
  }
}

}  // namespace video_player_linux
