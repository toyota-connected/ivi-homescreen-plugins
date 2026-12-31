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

#ifndef PLUGINS_CAMERA_PICTURE_H_
#define PLUGINS_CAMERA_PICTURE_H_

#include <cstdio>
#include <string>

#include "libcamera_still.h"

namespace camera_plugin {

// The mean of the picture's luma, 0 to 255.
double LumaMean(const StillFrame& frame);

// Writes |frame| as a JPEG, turned |rotation| degrees counterclockwise (0,
// 90, 180 or 270).  False, with the reason in |error|, on failure.
bool WritePictureJpeg(std::FILE* out,
                      const StillFrame& frame,
                      int rotation,
                      int quality,
                      std::string* error);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PICTURE_H_
