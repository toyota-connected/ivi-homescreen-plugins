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

#ifndef PLUGINS_VIDEO_PLAYER_LINUX_MEDIA_DISCOVERY_H_
#define PLUGINS_VIDEO_PLAYER_LINUX_MEDIA_DISCOVERY_H_

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gst/gst.h>

namespace video_player_linux {

/// Media stream information populated by `GstDiscoverer` before player
/// construction. Carries everything required to decide between A/V and
/// audio-only modes and to seed the initial Flutter event payloads.
struct MediaInfo {
  // The picture's size.
  int width = 0;
  int height = 0;
  // Columns and rows a decoder adds past the picture; see PictureSize().
  int pad_right = 0;
  int pad_bottom = 0;
  gint64 duration = 0;
  bool has_video = false;
  bool has_audio = false;
  gint n_audio_streams = 0;
  std::string audio_codec;
  int audio_channels = 0;
  int audio_sample_rate = 0;

  // Embedded album art (typically front cover) extracted from tags.
  std::vector<uint8_t> album_art;
  std::string album_art_mime;

  // Text metadata extracted from tags.
  std::string title;
  std::string artist;
  std::string album;
  std::string album_artist;
  std::string genre;
  int track_number = 0;
};

// How long one probe may take.  A source that does not answer, such as an
// RTSP camera that is switched off, takes all of it.
constexpr int kDiscoveryTimeoutSeconds = 10;

// The most a decoder pads a picture by in one direction: less than one coding
// block, which is at most 64 samples wide.
constexpr int kMaxDecoderPadding = 63;

// A hardware decoder may deliver whole coding blocks, so that a 640x360
// stream arrives as 640x368 frames whose last 8 rows are not picture.  The
// stream's own caps name the size meant to be shown.  Given those and the
// size of the decoded frames, sets |width| and |height| to the picture's size
// and |pad_right| and |pad_bottom| to what the decoder added.  Without a
// usable size in |stream_caps|, or when the two differ by more than padding
// can explain, the decoded size is the picture's and the padding is zero.
void PictureSize(const GstCaps* stream_caps,
                 int decoded_width,
                 int decoded_height,
                 int& width,
                 int& height,
                 int& pad_right,
                 int& pad_bottom);

// Probes the media at |url| for video, audio, embedded album art and text
// metadata, and waits for the answer on the calling thread.  Returns false
// when there is nothing playable.
bool DiscoverMedia(const char* url, MediaInfo& info);

// Probes media on a thread of its own, one at a time and in the order
// submitted, so the caller never waits for a source.
class DiscoveryWorker {
 public:
  // Runs on the worker's thread with the answer for one Submit().
  using Done = std::function<void(uint64_t id, bool found, MediaInfo info)>;

  explicit DiscoveryWorker(Done done);

  // Ends as CancelAll() does and joins the thread.  It does not wait for a
  // probe in flight.
  ~DiscoveryWorker();

  DiscoveryWorker(const DiscoveryWorker&) = delete;
  DiscoveryWorker& operator=(const DiscoveryWorker&) = delete;

  // Any thread.
  void Submit(uint64_t id, std::string url);

  // Drops the probes not yet started and abandons the one in flight, without
  // an answer for any of them.  A probe that had already finished may still
  // answer.  Any thread but the worker's.
  void CancelAll();

 private:
  enum class Outcome { kFound, kNotFound, kCancelled };

  void Work();
  Outcome Probe(const std::string& url, uint64_t generation, MediaInfo& info);
  bool Cancelled(uint64_t generation);

  const Done done_;
  GMainContext* const context_;
  std::mutex mutex_;
  std::condition_variable wake_;
  std::deque<std::pair<uint64_t, std::string>> queue_;
  // Probes started under an older generation are cancelled.
  uint64_t generation_{0};
  bool stop_{false};
  // Last, so that everything above exists when the thread starts.
  std::thread thread_;
};

}  // namespace video_player_linux

#endif  // PLUGINS_VIDEO_PLAYER_LINUX_MEDIA_DISCOVERY_H_
