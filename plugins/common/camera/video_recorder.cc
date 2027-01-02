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

#include "video_recorder.h"

#include <utility>

#if defined(CAMERA_GSTREAMER)
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

#include <fmt/format.h>
#include <gst/app/gstappsrc.h>
#include <gst/audio/audio.h>
#include <gst/gst.h>
#include <gst/video/video.h>

#include "logging/logging.h"
#include "mp4_turn.h"
#include "recording_timeline.h"
#endif

namespace camera_plugin {

#if !defined(CAMERA_GSTREAMER)

struct VideoRecorder::Impl {};

bool VideoRecorder::Available() {
  return false;
}
VideoRecorder::VideoRecorder(Settings /*settings*/) {}
VideoRecorder::~VideoRecorder() = default;
std::optional<std::string> VideoRecorder::Begin() {
  return "built without GStreamer";
}
void VideoRecorder::AddPicture(const I420Picture& /*picture*/,
                               int64_t /*time*/) {}
void VideoRecorder::AddSound(const int16_t* /*samples*/,
                             int64_t /*frames*/,
                             int64_t /*time*/) {}
void VideoRecorder::Pause(int64_t /*now*/) {}
void VideoRecorder::Resume(int64_t /*now*/) {}
std::optional<std::string> VideoRecorder::Finish() {
  return "built without GStreamer";
}

#else

namespace {

struct Unref {
  void operator()(GstElement* e) const { gst_object_unref(e); }
  void operator()(GstBus* b) const { gst_object_unref(b); }
  void operator()(GstMessage* m) const { gst_message_unref(m); }
  void operator()(GstBuffer* b) const { gst_buffer_unref(b); }
};
template <typename T>
using Ref = std::unique_ptr<T, Unref>;

// H.264 encoders, in hardware first.
constexpr std::array kVideoEncoders = {"v4l2h264enc", "vah264enc",
                                       "vah264lpenc", "x264enc", "openh264enc"};
constexpr std::array kSoundEncoders = {"fdkaacenc", "avenc_aac", "voaacenc",
                                       "faac"};
constexpr int kSoundBitrate = 128000;
constexpr GstClockTime kTryTimeout = 3 * GST_SECOND;
constexpr GstClockTime kFinishTimeout = 10 * GST_SECOND;
// Pictures waiting for the encoder: more are left out.
constexpr int kPicturesWaiting = 15;

// The file is written in pieces of this many ms, each with its index, so that a
// full disk or a crash costs only the last.  A whole index comes at the end.
constexpr int kPieceMs = 1000;

// A launch description of |name| with its settings, each encoder its own way.
std::string VideoEncoder(const std::string& name,
                         const int64_t bitrate,
                         const int key_interval) {
  const std::string bits = std::to_string(bitrate);
  const std::string kilobits =
      std::to_string(std::max<int64_t>(bitrate / 1000, 1));
  const std::string key = std::to_string(key_interval);
  if (name == "v4l2h264enc") {
    // The Raspberry Pi's takes nothing over level 1 unless it is told.
    return name + " extra-controls=\"controls,video_bitrate=" + bits +
           ",h264_i_frame_period=" + key + "\" ! video/x-h264,level=(string)4";
  }
  if (name == "vah264enc" || name == "vah264lpenc") {
    return name + " bitrate=" + kilobits + " key-int-max=" + key;
  }
  if (name == "x264enc") {
    // Pictures in their order: a file in pieces would show them later than
    // their sound.
    return name + " speed-preset=superfast bframes=0 bitrate=" + kilobits +
           " key-int-max=" + key;
  }
  if (name == "openh264enc") {
    return name + " rate-control=bitrate complexity=low slice-mode=auto" +
           " bitrate=" + bits + " gop-size=" + key;
  }
  return name;
}

bool Exists(const char* element) {
  GstElementFactory* factory = gst_element_factory_find(element);
  if (factory == nullptr) {
    return false;
  }
  gst_object_unref(factory);
  return true;
}

Ref<GstElement> Launch(const std::string& description, std::string* why) {
  GError* error = nullptr;
  GstElement* pipeline = gst_parse_launch_full(
      description.c_str(), nullptr, GST_PARSE_FLAG_FATAL_ERRORS, &error);
  if (error != nullptr) {
    *why = error->message;
    g_error_free(error);
    if (pipeline != nullptr) {
      gst_object_unref(gst_object_ref_sink(pipeline));
    }
    return nullptr;
  }
  return Ref<GstElement>(GST_ELEMENT(gst_object_ref_sink(pipeline)));
}

std::string ErrorText(GstMessage* message) {
  GError* error = nullptr;
  gst_message_parse_error(message, &error, nullptr);
  std::string why = error != nullptr ? error->message : "unknown error";
  g_clear_error(&error);
  // It is put into sentences.
  while (!why.empty() && why.back() == '.') {
    why.pop_back();
  }
  return why;
}

// Waits for the pipeline's end.  Gives the reason if it did not get there.
std::optional<std::string> WaitForEnd(GstElement* pipeline,
                                      const GstClockTime timeout) {
  const Ref<GstBus> bus(gst_element_get_bus(pipeline));
  const Ref<GstMessage> message(gst_bus_timed_pop_filtered(
      bus.get(), timeout,
      static_cast<GstMessageType>(GST_MESSAGE_EOS | GST_MESSAGE_ERROR)));
  if (!message) {
    return "no end in time";
  }
  if (GST_MESSAGE_TYPE(message.get()) == GST_MESSAGE_EOS) {
    return std::nullopt;
  }
  return ErrorText(message.get());
}

// Runs a few pictures or some sound through |description|, which an encoder
// that is there but does not work, or not at this size, does not pass.
bool Works(const std::string& description) {
  std::string why;
  const Ref<GstElement> pipeline = Launch(description, &why);
  if (!pipeline) {
    ihs::log::debug("[VideoRecorder] {}: {}", description, why);
    return false;
  }
  gst_element_set_state(pipeline.get(), GST_STATE_PLAYING);
  const auto failed = WaitForEnd(pipeline.get(), kTryTimeout);
  gst_element_set_state(pipeline.get(), GST_STATE_NULL);
  if (failed) {
    ihs::log::debug("[VideoRecorder] {}: {}", description, *failed);
  }
  return !failed;
}

GstAppSrc* FindSource(GstElement* pipeline, const char* name) {
  GstElement* found = gst_bin_get_by_name(GST_BIN(pipeline), name);
  if (found == nullptr) {
    return nullptr;
  }
  // The pipeline keeps it.
  gst_object_unref(found);
  return GST_APP_SRC(found);
}

}  // namespace

struct VideoRecorder::Impl {
  explicit Impl(Settings s) : settings(std::move(s)) {}

  const Settings settings;
  std::mutex mutex;
  // The rest is under |mutex|.
  RecordingTimeline timeline;
  Ref<GstElement> pipeline;
  // In |pipeline|; no |sound| where it is recorded without.
  GstAppSrc* video{};
  GstAppSrc* sound{};
  GstVideoInfo info{};
  Ref<GstBuffer> silence;
  int pictures{};
  // Set on a thread of GStreamer's, without |mutex|.
  std::atomic<bool> stopped{false};

  // Sees the pipeline's messages as they come.
  static GstBusSyncReply OnMessage(GstBus* bus,
                                   GstMessage* message,
                                   gpointer user_data);

  [[nodiscard]] size_t FrameBytes() const {
    return sizeof(int16_t) * static_cast<size_t>(settings.sound_channels);
  }
  [[nodiscard]] GstClockTime SoundTime(const int64_t frames) const {
    return gst_util_uint64_scale(static_cast<guint64>(frames), GST_SECOND,
                                 static_cast<guint64>(settings.sound_rate));
  }
  // Puts in |frames| of silence at |time|, a second at a time.
  void AddSilence(int64_t frames, int64_t time) const;
};

// static
GstBusSyncReply VideoRecorder::Impl::OnMessage(GstBus* /*bus*/,
                                               GstMessage* message,
                                               gpointer user_data) {
  auto& d = *static_cast<Impl*>(user_data);
  if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR &&
      !d.stopped.exchange(true)) {
    const std::string why = ErrorText(message);
    ihs::log::error("[VideoRecorder] the recording stopped: {}", why);
    if (d.settings.on_stopped) {
      d.settings.on_stopped(why);
    }
  }
  return GST_BUS_PASS;  // for Finish()
}

bool VideoRecorder::Available() {
  return true;
}

VideoRecorder::VideoRecorder(Settings settings)
    : impl_(std::make_unique<Impl>(std::move(settings))) {}

VideoRecorder::~VideoRecorder() {
  Finish();
}

std::optional<std::string> VideoRecorder::Begin() {
  Impl& d = *impl_;
  const Settings& s = d.settings;
  GError* error = nullptr;
  if (!gst_init_check(nullptr, nullptr, &error)) {
    std::string why = error != nullptr ? error->message : "GStreamer";
    g_clear_error(&error);
    return why;
  }
  for (const char* needed : {"mp4mux", "h264parse", "videoconvert"}) {
    if (!Exists(needed)) {
      return std::string("GStreamer has no ") + needed;
    }
  }

  const int fps_milli =
      std::max(static_cast<int>(std::lround(s.fps * 1000)), 1000);
  const std::string caps =
      "video/x-raw,format=I420,width=" + std::to_string(s.width) +
      ",height=" + std::to_string(s.height) +
      ",framerate=" + std::to_string(fps_milli) +
      "/1000,colorimetry=bt601,interlace-mode=progressive,"
      "pixel-aspect-ratio=1/1";
  // A tenth of a bit for each pixel: 6 Mbit/s for 1920x1080 at 30.
  const int64_t bitrate =
      s.video_bitrate > 0 ? s.video_bitrate
                          : std::max<int64_t>(static_cast<int64_t>(s.width) *
                                                  s.height * fps_milli / 10000,
                                              200000);
  const int key_interval = std::max(fps_milli * 2 / 1000, 1);

  std::vector<std::string> names = s.encoders;
  if (names.empty()) {
    names.assign(kVideoEncoders.begin(), kVideoEncoders.end());
  }
  std::string video;
  for (const std::string& name : names) {
    if (!Exists(name.c_str())) {
      continue;
    }
    const std::string encoder = VideoEncoder(name, bitrate, key_interval);
    if (Works(fmt::format(
            "videotestsrc num-buffers=3 ! {} ! videoconvert ! {} ! fakesink",
            caps, encoder))) {
      video = encoder;
      ihs::log::info("[VideoRecorder] {}x{} by {}, {} bit/s", s.width, s.height,
                     name, bitrate);
      break;
    }
    ihs::log::warn("[VideoRecorder] {} does not work here for {}x{}", name,
                   s.width, s.height);
  }
  if (video.empty()) {
    return "no H.264 encoder that works for this size";
  }

  const std::string sound_caps =
      "audio/x-raw,format=" + std::string(GST_AUDIO_NE(S16)) +
      ",layout=interleaved,rate=" + std::to_string(s.sound_rate) +
      ",channels=" + std::to_string(s.sound_channels);
  std::string sound;
  if (s.sound) {
    for (const char* name : kSoundEncoders) {
      const std::string encoder =
          fmt::format("audioconvert ! audioresample ! {} bitrate={}", name,
                      s.sound_bitrate > 0 ? s.sound_bitrate : kSoundBitrate);
      if (Exists(name) &&
          Works(fmt::format("audiotestsrc num-buffers=3 ! {} ! {} ! fakesink",
                            sound_caps, encoder))) {
        sound = encoder;
        break;
      }
    }
    if (sound.empty()) {
      return "no AAC encoder that works";
    }
  }

  std::string description =
      "mp4mux name=mux fragment-duration=" + std::to_string(kPieceMs) +
      " ! filesink name=file async=false "
      "appsrc name=video format=time max-bytes=0 max-buffers=" +
      std::to_string(kPicturesWaiting) +
      " leaky-type=upstream ! videoconvert ! " + video +
      " ! h264parse ! queue max-size-buffers=0 max-size-bytes=0 "
      "max-size-time=0 ! mux.";
  if (!sound.empty()) {
    description += " appsrc name=sound format=time max-bytes=0 ! " + sound +
                   " ! aacparse ! queue max-size-buffers=0 max-size-bytes=0 "
                   "max-size-time=0 ! mux.";
  }
  std::string why;
  Ref<GstElement> pipeline = Launch(description, &why);
  if (!pipeline) {
    return why;
  }
  GstElement* file = gst_bin_get_by_name(GST_BIN(pipeline.get()), "file");
  g_object_set(file, "location", s.path.c_str(), nullptr);
  gst_object_unref(file);

  const std::lock_guard lock(d.mutex);
  d.video = FindSource(pipeline.get(), "video");
  d.sound = sound.empty() ? nullptr : FindSource(pipeline.get(), "sound");
  GstCaps* video_caps = gst_caps_from_string(caps.c_str());
  gst_video_info_from_caps(&d.info, video_caps);
  gst_app_src_set_caps(d.video, video_caps);
  gst_caps_unref(video_caps);
  if (d.sound) {
    GstCaps* parsed = gst_caps_from_string(sound_caps.c_str());
    gst_app_src_set_caps(d.sound, parsed);
    gst_caps_unref(parsed);
    const size_t bytes = d.FrameBytes() * static_cast<size_t>(s.sound_rate);
    d.silence.reset(gst_buffer_new_allocate(nullptr, bytes, nullptr));
    gst_buffer_memset(d.silence.get(), 0, 0, bytes);
  }
  if (gst_element_set_state(pipeline.get(), GST_STATE_PLAYING) ==
      GST_STATE_CHANGE_FAILURE) {
    why = WaitForEnd(pipeline.get(), 0).value_or("GStreamer did not start");
    gst_element_set_state(pipeline.get(), GST_STATE_NULL);
    d.video = nullptr;
    d.sound = nullptr;
    return why;
  }
  const Ref<GstBus> bus(gst_element_get_bus(pipeline.get()));
  gst_bus_set_sync_handler(bus.get(), &Impl::OnMessage, &d, nullptr);
  d.pipeline = std::move(pipeline);
  return std::nullopt;
}

void VideoRecorder::Impl::AddSilence(int64_t frames, int64_t time) const {
  while (frames > 0) {
    const int64_t some = std::min<int64_t>(frames, settings.sound_rate);
    // Shares the silence's memory.
    GstBuffer* buffer =
        gst_buffer_copy_region(silence.get(), GST_BUFFER_COPY_MEMORY, 0,
                               static_cast<gsize>(some) * FrameBytes());
    GST_BUFFER_PTS(buffer) = static_cast<GstClockTime>(time);
    GST_BUFFER_DURATION(buffer) = SoundTime(some);
    gst_app_src_push_buffer(sound, buffer);
    time += static_cast<int64_t>(SoundTime(some));
    frames -= some;
  }
}

void VideoRecorder::AddPicture(const I420Picture& picture, const int64_t time) {
  Impl& d = *impl_;
  const std::lock_guard lock(d.mutex);
  if (!d.pipeline || d.stopped) {
    return;
  }
  const auto at = d.timeline.Picture(time);
  if (!at) {
    return;
  }
  GstBuffer* buffer =
      gst_buffer_new_allocate(nullptr, GST_VIDEO_INFO_SIZE(&d.info), nullptr);
  GstMapInfo map;
  if (buffer == nullptr || !gst_buffer_map(buffer, &map, GST_MAP_WRITE)) {
    gst_clear_buffer(&buffer);
    return;
  }
  const std::array<std::pair<const uint8_t*, int>, 3> planes = {
      {{picture.y, picture.y_stride},
       {picture.u, picture.u_stride},
       {picture.v, picture.v_stride}}};
  for (guint i = 0; i < planes.size(); ++i) {
    const auto& [from, from_stride] = planes.at(i);
    uint8_t* to = map.data + GST_VIDEO_INFO_PLANE_OFFSET(&d.info, i);
    const auto to_stride =
        static_cast<ptrdiff_t>(GST_VIDEO_INFO_PLANE_STRIDE(&d.info, i));
    const auto bytes =
        static_cast<size_t>(GST_VIDEO_INFO_COMP_WIDTH(&d.info, i));
    for (int row = 0; row < GST_VIDEO_INFO_COMP_HEIGHT(&d.info, i); ++row) {
      std::memcpy(to + row * to_stride,
                  from + static_cast<ptrdiff_t>(row) * from_stride, bytes);
    }
  }
  gst_buffer_unmap(buffer, &map);
  GST_BUFFER_PTS(buffer) = static_cast<GstClockTime>(*at);
  if (gst_app_src_push_buffer(d.video, buffer) == GST_FLOW_OK) {
    ++d.pictures;
  }
  if (d.sound) {
    if (const auto fill = d.timeline.FillSound(d.settings.sound_rate)) {
      d.AddSilence(fill->silence, fill->time);
    }
  }
}

void VideoRecorder::AddSound(const int16_t* samples,
                             const int64_t frames,
                             const int64_t time) {
  Impl& d = *impl_;
  const std::lock_guard lock(d.mutex);
  // Once it has stopped, nothing takes the sound away.
  if (!d.pipeline || !d.sound || d.stopped) {
    return;
  }
  const auto add = d.timeline.AddSound(time, frames, d.settings.sound_rate);
  if (!add) {
    return;
  }
  d.AddSilence(add->silence, add->time);
  const int64_t rest = frames - add->skip;
  const size_t bytes = static_cast<size_t>(rest) * d.FrameBytes();
  GstBuffer* buffer = gst_buffer_new_allocate(nullptr, bytes, nullptr);
  if (buffer == nullptr) {
    return;
  }
  gst_buffer_fill(buffer, 0, samples + add->skip * d.settings.sound_channels,
                  bytes);
  GST_BUFFER_PTS(buffer) =
      static_cast<GstClockTime>(add->time) + d.SoundTime(add->silence);
  GST_BUFFER_DURATION(buffer) = d.SoundTime(rest);
  gst_app_src_push_buffer(d.sound, buffer);
}

void VideoRecorder::Pause(const int64_t now) {
  const std::lock_guard lock(impl_->mutex);
  impl_->timeline.Pause(now);
}

void VideoRecorder::Resume(const int64_t now) {
  const std::lock_guard lock(impl_->mutex);
  impl_->timeline.Resume(now);
}

std::optional<std::string> VideoRecorder::Finish() {
  Impl& d = *impl_;
  Ref<GstElement> pipeline;
  int pictures = 0;
  {
    const std::lock_guard lock(d.mutex);
    if (!d.pipeline) {
      return "not recording";
    }
    gst_app_src_end_of_stream(d.video);
    if (d.sound) {
      gst_app_src_end_of_stream(d.sound);
    }
    pipeline = std::move(d.pipeline);
    d.video = nullptr;
    d.sound = nullptr;
    pictures = d.pictures;
  }
  // Without a picture there is no end to wait for.
  auto why = pictures == 0 ? std::optional<std::string>("no picture came")
                           : WaitForEnd(pipeline.get(), kFinishTimeout);
  gst_element_set_state(pipeline.get(), GST_STATE_NULL);
  if (why && TrimMp4(d.settings.path)) {
    ihs::log::warn("[VideoRecorder] {} ends early: {}", d.settings.path, *why);
    why.reset();
  }
  const int clockwise = (360 - d.settings.rotation) % 360;
  if (!why && clockwise != 0 && !TurnMp4(d.settings.path, clockwise)) {
    ihs::log::warn("[VideoRecorder] could not write the turn into {}",
                   d.settings.path);
  }
  return why;
}

#endif

}  // namespace camera_plugin
