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

#ifndef PLUGINS_CAMERA_EXPOSURE_SETTLER_H_
#define PLUGINS_CAMERA_EXPOSURE_SETTLER_H_

#include <array>
#include <cstddef>
#include <optional>

namespace camera_plugin {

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
  // times its gain, in any unit, if known.  True if the exposure has settled.
  bool Add(double luma, std::optional<double> exposure);

 private:
  std::array<double, kFrames> lumas_{};
  // 0 where it is not known.
  std::array<double, kFrames> exposures_{};
  size_t count_{};
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_EXPOSURE_SETTLER_H_
