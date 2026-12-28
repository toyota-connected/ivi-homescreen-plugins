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

#include "media_discovery.h"

#include <gst/pbutils/pbutils.h>
#include <gst/tag/tag.h>

#include <plugins/common/logging.h>

namespace video_player_linux {

namespace {

const char* ResultName(const GstDiscovererResult result) {
  switch (result) {
    case GST_DISCOVERER_OK:
      return "ok";
    case GST_DISCOVERER_URI_INVALID:
      return "invalid URI";
    case GST_DISCOVERER_ERROR:
      return "error";
    case GST_DISCOVERER_TIMEOUT:
      return "timed out";
    case GST_DISCOVERER_BUSY:
      return "busy";
    case GST_DISCOVERER_MISSING_PLUGINS:
      return "missing plugins";
  }
  return "unknown";
}

// Fills |info| from a finished probe.  |disc_info| may be null, and |err| is
// what the probe reported with it.  Returns false when there is nothing
// playable.
bool ReadMediaInfo(GstDiscovererInfo* disc_info,
                   const GError* err,
                   const char* url,
                   MediaInfo& info) {
  const GstDiscovererResult result =
      disc_info ? gst_discoverer_info_get_result(disc_info)
                : GST_DISCOVERER_ERROR;
  if (result != GST_DISCOVERER_OK) {
    // A probe that ran out of time, for one, comes without an error.
    ihs::log::error("[VideoPlayer] Discovery failed for {}: {}", url,
                    err ? err->message : ResultName(result));
    return false;
  }

  info.duration =
      static_cast<gint64>(gst_discoverer_info_get_duration(disc_info));

  if (GList* video_streams = gst_discoverer_info_get_video_streams(disc_info)) {
    auto* stream_info =
        static_cast<GstDiscovererStreamInfo*>(video_streams->data);
    if (GST_IS_DISCOVERER_VIDEO_INFO(stream_info)) {
      auto* vinfo = GST_DISCOVERER_VIDEO_INFO(stream_info);
      GstCaps* stream_caps = gst_discoverer_stream_info_get_caps(stream_info);
      PictureSize(stream_caps,
                  static_cast<int>(gst_discoverer_video_info_get_width(vinfo)),
                  static_cast<int>(gst_discoverer_video_info_get_height(vinfo)),
                  info.width, info.height, info.pad_right, info.pad_bottom);
      if (stream_caps != nullptr) {
        gst_caps_unref(stream_caps);
      }
      info.has_video = true;
    }
    gst_discoverer_stream_info_list_free(video_streams);
  }

  if (GList* audio_streams = gst_discoverer_info_get_audio_streams(disc_info)) {
    info.has_audio = true;
    info.n_audio_streams = static_cast<gint>(g_list_length(audio_streams));
    auto* stream_info =
        static_cast<GstDiscovererStreamInfo*>(audio_streams->data);
    if (GST_IS_DISCOVERER_AUDIO_INFO(stream_info)) {
      auto* ainfo = GST_DISCOVERER_AUDIO_INFO(stream_info);
      info.audio_channels =
          static_cast<int>(gst_discoverer_audio_info_get_channels(ainfo));
      info.audio_sample_rate =
          static_cast<int>(gst_discoverer_audio_info_get_sample_rate(ainfo));
    }
    gst_discoverer_stream_info_list_free(audio_streams);
  }

  if (!info.has_video && !info.has_audio) {
    ihs::log::error("[VideoPlayer] No playable streams in {}", url);
    return false;
  }

  // Embedded album art + text metadata.
  if (const GstTagList* tags = gst_discoverer_info_get_tags(disc_info)) {
    GstSample* image_sample = nullptr;
    if (gst_tag_list_get_sample(tags, GST_TAG_IMAGE, &image_sample) ||
        gst_tag_list_get_sample(tags, GST_TAG_PREVIEW_IMAGE, &image_sample)) {
      GstBuffer* buf = gst_sample_get_buffer(image_sample);
      GstCaps* caps = gst_sample_get_caps(image_sample);
      GstMapInfo map;
      if (buf && gst_buffer_map(buf, &map, GST_MAP_READ)) {
        // Cap embedded album art at 10 MB to defend against malformed
        // / malicious media files with absurdly large embedded images.
        // Real-world cover art is typically 200-500 KB; anything beyond
        // a few MB is almost certainly garbage we don't want to ferry
        // through the platform channel.
        constexpr size_t kMaxAlbumArtBytes =
            static_cast<size_t>(10) * 1024 * 1024;
        if (map.size > 0 && map.size <= kMaxAlbumArtBytes) {
          info.album_art.assign(map.data, map.data + map.size);
          if (caps) {
            if (const gchar* name =
                    gst_structure_get_name(gst_caps_get_structure(caps, 0))) {
              info.album_art_mime = name;
            }
          }
        } else if (map.size > kMaxAlbumArtBytes) {
          ihs::log::warn(
              "[VideoPlayer] Embedded album art is {} bytes (>{} MB cap); "
              "ignoring.",
              map.size, kMaxAlbumArtBytes / (static_cast<size_t>(1024) * 1024));
        }
        gst_buffer_unmap(buf, &map);
      }
      gst_sample_unref(image_sample);
    }

    auto take_string = [&](const char* tag, std::string& dst) {
      gchar* val = nullptr;
      if (gst_tag_list_get_string(tags, tag, &val) && val) {
        dst = val;
        g_free(val);
      }
    };
    take_string(GST_TAG_TITLE, info.title);
    take_string(GST_TAG_ARTIST, info.artist);
    take_string(GST_TAG_ALBUM, info.album);
    take_string(GST_TAG_ALBUM_ARTIST, info.album_artist);
    take_string(GST_TAG_GENRE, info.genre);
    take_string(GST_TAG_AUDIO_CODEC, info.audio_codec);
    guint track_num = 0;
    if (gst_tag_list_get_uint(tags, GST_TAG_TRACK_NUMBER, &track_num)) {
      info.track_number = static_cast<int>(track_num);
    }
    // tags owned by disc_info — do not unref
  }

  IHS_DEBUG(
      "[VideoPlayer] Discovered: video={} ({}x{}), audio={} ({}ch/{}Hz), "
      "duration={}ns, art={}B",
      info.has_video, info.width, info.height, info.has_audio,
      info.audio_channels, info.audio_sample_rate, info.duration,
      info.album_art.size());

  return true;
}

GstDiscoverer* NewDiscoverer() {
  GError* err = nullptr;
  GstDiscoverer* discoverer =
      gst_discoverer_new(kDiscoveryTimeoutSeconds * GST_SECOND, &err);
  if (!discoverer) {
    ihs::log::error("[VideoPlayer] Failed to create discoverer: {}",
                    err ? err->message : "unknown");
  }
  g_clear_error(&err);
  return discoverer;
}

// What one asynchronous probe leaves for the thread that waits for it.
struct ProbeState {
  const char* url{nullptr};
  MediaInfo* info{nullptr};
  bool done{false};
  bool found{false};
  // The discoverer's pipeline, once it has made a source.  Owned.
  GstElement* pipeline{nullptr};
};

// The discoverer does not hand out its pipeline; the source is inside it.
void OnSource(GstDiscoverer* /* discoverer */,
              GstElement* source,
              gpointer user_data) {
  auto* state = static_cast<ProbeState*>(user_data);
  GstObject* top = GST_OBJECT(gst_object_ref(source));
  while (GstObject* parent = gst_object_get_parent(top)) {
    gst_object_unref(top);
    top = parent;
  }
  gst_clear_object(&state->pipeline);
  if (GST_IS_PIPELINE(top)) {
    state->pipeline = GST_ELEMENT(top);
  } else {
    gst_object_unref(top);
  }
}

void OnDiscovered(GstDiscoverer* /* discoverer */,
                  GstDiscovererInfo* disc_info,
                  const GError* err,
                  gpointer user_data) {
  auto* state = static_cast<ProbeState*>(user_data);
  state->found = ReadMediaInfo(disc_info, err, state->url, *state->info);
  state->done = true;
}

}  // namespace

void PictureSize(const GstCaps* stream_caps,
                 const int decoded_width,
                 const int decoded_height,
                 int& width,
                 int& height,
                 int& pad_right,
                 int& pad_bottom) {
  width = decoded_width;
  height = decoded_height;
  pad_right = 0;
  pad_bottom = 0;
  if (stream_caps == nullptr || gst_caps_is_empty(stream_caps) ||
      gst_caps_is_any(stream_caps)) {
    return;
  }
  const GstStructure* st = gst_caps_get_structure(stream_caps, 0);
  int stream_width = 0;
  int stream_height = 0;
  if (!gst_structure_get_int(st, "width", &stream_width) ||
      !gst_structure_get_int(st, "height", &stream_height) ||
      stream_width <= 0 || stream_height <= 0) {
    return;
  }
  const int right = decoded_width - stream_width;
  const int bottom = decoded_height - stream_height;
  if (right < 0 || bottom < 0 || right > kMaxDecoderPadding ||
      bottom > kMaxDecoderPadding) {
    return;
  }
  width = stream_width;
  height = stream_height;
  pad_right = right;
  pad_bottom = bottom;
}

bool DiscoverMedia(const char* url, MediaInfo& info) {
  GstDiscoverer* discoverer = NewDiscoverer();
  if (!discoverer) {
    return false;
  }
  GError* err = nullptr;
  GstDiscovererInfo* disc_info =
      gst_discoverer_discover_uri(discoverer, url, &err);
  const bool found = ReadMediaInfo(disc_info, err, url, info);
  g_clear_error(&err);
  if (disc_info) {
    gst_discoverer_info_unref(disc_info);
  }
  g_object_unref(discoverer);
  return found;
}

DiscoveryWorker::DiscoveryWorker(Done done)
    : done_(std::move(done)),
      context_(g_main_context_new()),
      thread_([this] { Work(); }) {}

DiscoveryWorker::~DiscoveryWorker() {
  {
    const std::lock_guard lock(mutex_);
    stop_ = true;
    ++generation_;
    queue_.clear();
  }
  wake_.notify_one();
  g_main_context_wakeup(context_);
  thread_.join();
  g_main_context_unref(context_);
}

void DiscoveryWorker::Submit(const uint64_t id, std::string url) {
  {
    const std::lock_guard lock(mutex_);
    queue_.emplace_back(id, std::move(url));
  }
  wake_.notify_one();
}

void DiscoveryWorker::CancelAll() {
  {
    const std::lock_guard lock(mutex_);
    ++generation_;
    queue_.clear();
  }
  // The probe in flight waits in this context, not on wake_.
  g_main_context_wakeup(context_);
}

bool DiscoveryWorker::Cancelled(const uint64_t generation) {
  const std::lock_guard lock(mutex_);
  return generation != generation_;
}

void DiscoveryWorker::Work() {
  // The discoverer delivers its answer through the thread's context.
  g_main_context_push_thread_default(context_);
  for (;;) {
    std::pair<uint64_t, std::string> request;
    uint64_t generation = 0;
    {
      std::unique_lock lock(mutex_);
      wake_.wait(lock, [this] { return stop_ || !queue_.empty(); });
      if (stop_) {
        break;
      }
      request = std::move(queue_.front());
      queue_.pop_front();
      generation = generation_;
    }
    MediaInfo info;
    const Outcome outcome = Probe(request.second, generation, info);
    if (outcome != Outcome::kCancelled) {
      done_(request.first, outcome == Outcome::kFound, std::move(info));
    }
  }
  g_main_context_pop_thread_default(context_);
}

DiscoveryWorker::Outcome DiscoveryWorker::Probe(const std::string& url,
                                                const uint64_t generation,
                                                MediaInfo& info) {
  GstDiscoverer* discoverer = NewDiscoverer();
  if (!discoverer) {
    return Outcome::kNotFound;
  }
  ProbeState state{url.c_str(), &info};
  g_signal_connect(discoverer, "discovered", G_CALLBACK(OnDiscovered), &state);
  g_signal_connect(discoverer, "source-setup", G_CALLBACK(OnSource), &state);
  gst_discoverer_start(discoverer);
  bool cancelled = false;
  if (gst_discoverer_discover_uri_async(discoverer, url.c_str())) {
    // CancelAll() and the destructor wake the context, and a wake-up that
    // comes before the wait starts still ends it.
    while (!state.done && !(cancelled = Cancelled(generation))) {
      g_main_context_iteration(context_, TRUE);
    }
  } else {
    ihs::log::error("[VideoPlayer] Discovery could not start for {}", url);
  }
  // gst_discoverer_stop() stops the pipeline of a probe still in flight while
  // it holds its lock, and the streams that go away with it take that lock
  // again: once the media's streams were known, it hung for good.  Stopped here
  // first, there are none left by then.  Seen with GStreamer 1.28.10:
  // https://gitlab.freedesktop.org/gstreamer/gstreamer/-/work_items/5576
  if (cancelled && state.pipeline != nullptr) {
    gst_element_set_state(state.pipeline, GST_STATE_READY);
  }
  // Ends a probe still in flight; nothing calls OnDiscovered after this.
  gst_discoverer_stop(discoverer);
  gst_clear_object(&state.pipeline);
  g_object_unref(discoverer);
  if (cancelled) {
    return Outcome::kCancelled;
  }
  return state.found ? Outcome::kFound : Outcome::kNotFound;
}

}  // namespace video_player_linux
