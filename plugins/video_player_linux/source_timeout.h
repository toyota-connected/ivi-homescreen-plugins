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

#ifndef PLUGINS_VIDEO_PLAYER_LINUX_SOURCE_TIMEOUT_H_
#define PLUGINS_VIDEO_PLAYER_LINUX_SOURCE_TIMEOUT_H_

#include <gst/gst.h>

namespace video_player_linux {

// How long an RTSP source waits for the first UDP packet before it turns to
// TCP, in microseconds.
inline constexpr guint64 kRtspUdpTimeoutUs = 1000000;

// Sets the timeout of a playbin source, if it has one: for an HTTP source how
// long it may take to answer, |http_seconds| or 0 for good, and for an RTSP
// source kRtspUdpTimeoutUs.  rtspsrc's is 64 bits wide.
inline void SetSourceTimeout(GstElement* source, const guint http_seconds) {
  const GParamSpec* spec =
      g_object_class_find_property(G_OBJECT_GET_CLASS(source), "timeout");
  if (spec == nullptr) {
    return;
  }
  if (G_PARAM_SPEC_VALUE_TYPE(spec) == G_TYPE_UINT64) {
    g_object_set(source, "timeout", kRtspUdpTimeoutUs, nullptr);
  } else {
    g_object_set(source, "timeout", http_seconds, nullptr);
  }
}

}  // namespace video_player_linux

#endif  // PLUGINS_VIDEO_PLAYER_LINUX_SOURCE_TIMEOUT_H_
