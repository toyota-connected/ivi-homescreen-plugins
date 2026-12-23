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

#ifndef PLUGINS_VIDEO_PLAYER_LINUX_SEEKING_H_
#define PLUGINS_VIDEO_PLAYER_LINUX_SEEKING_H_

#include <gst/gst.h>

namespace video_player_linux {

// Whether a pipeline's source can seek.  A live one, such as an RTSP camera,
// cannot, and refuses the seek that a change of speed is made with as well.
enum class Seekable {
  kYes,
  kNo,
  // The pipeline does not say.  None does before it has prerolled, and a
  // live one does not until it plays.
  kUnknown,
};

inline Seekable SourceSeekable(GstElement* pipeline) {
  GstQuery* query = gst_query_new_seeking(GST_FORMAT_TIME);
  Seekable result = Seekable::kUnknown;
  if (gst_element_query(pipeline, query)) {
    gboolean seekable = FALSE;
    gst_query_parse_seeking(query, nullptr, &seekable, nullptr, nullptr);
    result = seekable != FALSE ? Seekable::kYes : Seekable::kNo;
  }
  gst_query_unref(query);
  return result;
}

}  // namespace video_player_linux

#endif  // PLUGINS_VIDEO_PLAYER_LINUX_SEEKING_H_
