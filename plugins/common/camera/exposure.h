/*
 * Copyright 2026 Toyota Connected North America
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

#ifndef PLUGINS_COMMON_CAMERA_EXPOSURE_H_
#define PLUGINS_COMMON_CAMERA_EXPOSURE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace plugin_common_camera {

// Tells from the frames themselves when auto exposure has settled, for
// cameras whose libcamera pipeline does not say (only the Raspberry Pi's
// gives AeState).  It has when neither the brightness nor the exposure moved
// by more than a twentieth over the last frames.  The brightness alone can
// hold still for a while with the exposure still searching.
class ExposureSettler {
 public:
  // How many frames in a row must agree.
  static constexpr size_t kFrames = 6;

  // Adds a frame: the mean of its luma, 0 to 255, and its exposure time
  // times its gain, in any unit, if known, and its gain in times the sensor's
  // lowest.  True if the exposure has settled: never with a nearly white
  // picture whose exposure is not known, nor with a bright one whose gain is
  // raised.
  bool Add(double luma,
           std::optional<double> exposure,
           std::optional<double> gain = std::nullopt);

 private:
  std::array<double, kFrames> lumas_{};
  // 0 where it is not known.
  std::array<double, kFrames> exposures_{};
  size_t count_{};
};

// Whether a picture of this mean luma was taken in too little light, for the
// auto flash.  Auto exposure holds the brightness at about the same level in
// good light and in poor, so |gain|, in times the sensor's lowest, must be
// raised as well.  Without a gain it is dark when exposure fell well short of
// that level.
bool IsDark(double luma, std::optional<double> gain);

// The mean luma, 0 to 255, of some of a picture's pixels: every eighth of
// every sixteenth row.  |data| is the first pixel's luma, |step| the bytes from
// one pixel's to the next.
double SampleLuma(const uint8_t* data,
                  size_t stride,
                  size_t step,
                  uint32_t width,
                  uint32_t height);

}  // namespace plugin_common_camera

#endif  // PLUGINS_COMMON_CAMERA_EXPOSURE_H_
