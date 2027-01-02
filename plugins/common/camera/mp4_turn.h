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

#ifndef PLUGINS_COMMON_CAMERA_MP4_TURN_H
#define PLUGINS_COMMON_CAMERA_MP4_TURN_H

#include <string>

namespace camera_plugin {

// Writes into the finished MP4 file at |path| that players are to show its
// video turned |clockwise| degrees: 0, 90, 180 or 270.  GStreamer's mp4mux does
// so only in later versions than 1.24.  False if the file has no video track or
// cannot be changed.
bool TurnMp4(const std::string& path, int clockwise);

// Cuts the MP4 file at |path|, which was written in pieces until something
// stopped it, after its last whole piece, and writes its length, which comes
// only at the end otherwise.  False, and the file is as it was, if
// there is none.
bool TrimMp4(const std::string& path);

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_MP4_TURN_H
