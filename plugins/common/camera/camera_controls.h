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

#ifndef PLUGINS_COMMON_CAMERA_CAMERA_CONTROLS_H
#define PLUGINS_COMMON_CAMERA_CAMERA_CONTROLS_H

namespace camera_plugin {

// Exposure offsets, in EV, are taken from -2 to 2 in thirds.
constexpr double kMaxExposureOffset = 2.0;
constexpr double kExposureOffsetStep = 1.0 / 3.0;
// |offset| to the nearest step, kept in range.
double RoundExposureOffset(double offset);

// A camera's zoom, exposure and focus, whatever way they are reached.  What
// sets one says why it could not, or gives null.  On the platform thread.
class CameraControls {
 public:
  virtual ~CameraControls() = default;

  // The most SetZoom() takes: 1 for a camera without zoom.
  virtual double MaxZoom() = 0;
  // |level| is from 1 to MaxZoom().
  virtual const char* SetZoom(double level) = 0;
  virtual const char* LockExposure(bool locked) = 0;
  // Whether SetOffset() takes any, be it only with the exposure locked.
  virtual bool TakesOffsets() = 0;
  // |offset| is one RoundExposureOffset() gave.
  virtual const char* SetOffset(double offset) = 0;
  // A camera with a fixed focus takes either.
  virtual const char* LockFocus(bool locked) = 0;
  // Lets the camera choose its exposure and focus.
  virtual void Reset() = 0;

 protected:
  CameraControls() = default;
  CameraControls(const CameraControls&) = default;
  CameraControls& operator=(const CameraControls&) = default;
};

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_CAMERA_CONTROLS_H
