/*
 * Copyright 2020-2025 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERA_MODES_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERA_MODES_H

#include <cstdint>
#include <optional>
#include <vector>

struct spa_pod;

// The picture formats the plugin can show.
enum class CameraFormat { kYuy2, kNv12, kMjpeg };

// "YUY2", "NV12" or "MJPEG".
const char* CameraFormatName(CameraFormat format);

struct CameraSize {
  uint32_t width{};
  uint32_t height{};
  bool operator==(const CameraSize& o) const {
    return width == o.width && height == o.height;
  }
};

// Frames per second, as a fraction: 30/1 or 30000/1001.
struct CameraRate {
  uint32_t num{};
  uint32_t denom{};
  bool operator==(const CameraRate& o) const {
    return num == o.num && denom == o.denom;
  }
  [[nodiscard]] double value() const {
    return denom == 0 ? 0.0 : static_cast<double>(num) / denom;
  }
};

// What a camera offers: a format in one size, or in any between two, at one of
// |rates| or any between |min_rate| and |max_rate|.  With neither it does not
// say.
struct CameraOffer {
  CameraFormat format{};
  CameraSize min_size;
  CameraSize max_size;
  std::vector<CameraRate> rates;
  std::optional<CameraRate> min_rate;
  std::optional<CameraRate> max_rate;
};

// What to ask it for.
struct CameraMode {
  CameraFormat format{CameraFormat::kYuy2};
  CameraSize size{640, 480};
  // Empty: the camera does not say, so it is not asked for one.
  std::optional<CameraRate> rate{CameraRate{30, 1}};
};

// What the app asked for.  Without |size|, the largest there is.
struct CameraWish {
  std::optional<CameraSize> size;
  double fps{30};
  // Take only this format.
  std::optional<CameraFormat> format;
  // The largest width or height that can be shown.
  uint32_t limit{UINT32_MAX};
};

// Adds the offers in |param|, one of a node's EnumFormat, to |offers|.  Formats
// the plugin cannot show add none.
void AddCameraOffers(const spa_pod* param, std::vector<CameraOffer>& offers);

// The size asked for, or else the largest that fits in it, or else the
// smallest.  In that size the lowest rate that is at least the one asked for,
// or else the highest; at the same rate YUY2, then NV12, then MJPEG, which
// costs a decode.  Empty if nothing offered can be shown.
std::optional<CameraMode> ChooseCameraMode(
    const std::vector<CameraOffer>& offers,
    const CameraWish& wish);

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_MODES_H
