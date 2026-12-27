/*
 * Copyright 2020-2024 Toyota Connected North America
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

#include "video_player.h"
#include "audio_sink.h"
#include "seeking.h"
#include "vk_frame_ring.h"

#include <flutter/event_channel.h>
#include <flutter/event_stream_handler.h>
#include <flutter/event_stream_handler_functions.h>
#include <flutter/plugin_registrar_homescreen.h>
#include <flutter/standard_method_codec.h>
#include <memory>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <string_view>

#include <gst/audio/audio.h>
#include <gst/tag/tag.h>

#include <backend/backend.h>
#include <ihs/ihs.h>
#include <plugins/common/common.h>
#include <utility>

#define GSTREAMER_DEBUG 0

namespace video_player_linux {

// Serialize access to the shared EGL texture context across all players.
// EGL contexts can only be current on one thread at a time.
static std::mutex g_texture_context_mutex;

// The players that share this GPU's conversion budget, or null when it has
// none.  Made by the first player with a GL context, which must be current.
static ConvertGroup* GetConvertGroup() {
  // Never deleted: a streaming thread may still draw while the process exits.
  static ConvertGroup* const group = []() -> ConvertGroup* {
    const auto text = [](const GLenum name) {
      const auto* s = reinterpret_cast<const char*>(glGetString(name));
      return std::string_view(s != nullptr ? s : "");
    };
    const ConvertBudget budget =
        ChooseConvertBudget(text(GL_VENDOR), text(GL_RENDERER),
                            std::getenv("VIDEO_PLAYER_CONVERT_RATE"));
    if (budget.rate == 0) {
      return nullptr;
    }
    ihs::log::info(
        "[VideoPlayer] conversion budget: {} megapixels a second ({})",
        budget.rate, budget.why);
    return new ConvertGroup(budget);
  }();
  return group;
}

// Whether the shell takes a GL texture that changes size (ABI 1.27).
static bool ShellTakesPerFrameGl() {
  const IhsApi* api = ihs_get_api(IHS_SHARED_ABI_MAJOR << 16);
  return api != nullptr && IHS_ABI_MINOR(api->abi_version) >= 27;
}

static int64_t NowMs() {
  return g_get_monotonic_time() / 1000;
}

// Paces audio as a real sink would, or a clip would not play at its speed.
static GstElement* MakeSilentSink() {
  GstElement* sink = gst_element_factory_make("fakesink", "fake-audio");
  if (sink) {
    g_object_set(sink, "sync", TRUE, nullptr);
  }
  return sink;
}

// Reported when the pipeline fails to start and the bus has not said why.
static constexpr char kLoadFailed[] = "Failed to load the media";

typedef enum {
  GST_PLAY_FLAG_AUDIO = 1 << 0,
  GST_PLAY_FLAG_VIDEO = 1 << 1,
  GST_PLAY_FLAG_TEXT = 1 << 2,
  GST_PLAY_FLAG_NATIVE_VIDEO = 1 << 6,
  GST_PLAY_FLAG_SOFT_COLORBALANCE = 1 << 10
} GstPlayFlags;

// Audio-only synthetic player IDs start at 0x7F000000 to avoid colliding
// with GL texture IDs (which are small positive integers).
static std::atomic<int64_t> g_audio_player_id_counter{0x7F000000};

VideoPlayer::VideoPlayer(flutter::PluginRegistrarDesktop* registrar,
                         std::string uri,
                         std::map<std::string, std::string> http_headers,
                         const MediaInfo& info)
    : m_registrar(registrar),
      uri_(std::move(uri)),
      http_headers_(std::move(http_headers)),
      width_(info.width),
      height_(info.height),
      pad_right_(info.pad_right),
      pad_bottom_(info.pad_bottom),
      duration_(info.duration),
      has_video_(info.has_video),
      initial_album_art_(info.album_art),
      initial_album_art_mime_(info.album_art_mime),
      title_(info.title),
      artist_(info.artist),
      album_(info.album),
      album_artist_(info.album_artist),
      genre_(info.genre),
      track_number_(info.track_number),
      audio_codec_(info.audio_codec),
      audio_channels_(info.audio_channels),
      audio_sample_rate_(info.audio_sample_rate) {
  IHS_DEBUG(
      "[VideoPlayer] uri: {}, http_headers: {}, size: {} x {}, duration: {}, "
      "has_video: {}",
      uri_.c_str(), http_headers_.size(), width_, height_, duration_,
      has_video_);

  gst_video_info_init(&info_);

  // Validate dimensions only when video is expected.
  if (pad_right_ > 0 || pad_bottom_ > 0) {
    ihs::log::info(
        "[VideoPlayer] The decoder's frames are {}x{} for a {}x{} picture; "
        "the padding is left out",
        width_ + pad_right_, height_ + pad_bottom_, width_, height_);
  }
  if (has_video_ && (width_ <= 0 || height_ <= 0)) {
    ihs::log::error("[VideoPlayer] Invalid dimensions: {}x{}", width_, height_);
    m_valid = false;
    return;
  }

  std::lock_guard buffer_lock(buffer_mutex_);

  // On a Vulkan backend there is no GL context; frames go to the engine as
  // VkImage textures instead (flutter/flutter#188855).
  if (has_video_) {
    vk_ring_ = VkFrameRing::Create(static_cast<uint32_t>(width_),
                                   static_cast<uint32_t>(height_));
  }

  if (has_video_ && vk_ring_) {
    vk_texture_ =
        std::make_shared<flutter::TextureVariant>(flutter::GpuSurfaceTexture(
            kFlutterDesktopGpuSurfaceTypeVkImage,
            [ring = vk_ring_.get()](size_t /* width */, size_t /* height */)
                -> const FlutterDesktopGpuSurfaceDescriptor* {
              return ring->Acquire();
            }));
    // The registrar keeps a pointer into the variant and calls back on every
    // frame, so it stays alive until unregistration completes (Dispose).
    m_texture_id =
        m_registrar->texture_registrar()->RegisterTexture(vk_texture_.get());
    if (m_texture_id < 0) {
      ihs::log::error("[VideoPlayer] Vulkan texture registration failed");
      m_valid = false;
      return;
    }
    IHS_DEBUG("[VideoPlayer] Registered Vulkan texture_id={}", m_texture_id);
  } else if (has_video_) {
    /// Setup OpenGL
    {
      std::lock_guard ctx_lock(g_texture_context_mutex);
      // Without a current context the shader would be built against nothing
      // and the texture could not be registered.
      if (!m_registrar->texture_registrar()->TextureMakeCurrent()) {
        ihs::log::error("[VideoPlayer] No texture context; cannot set up GL");
        m_valid = false;
        return;
      }
      // Double-buffer can be enabled via env var for flicker-sensitive cases.
      const bool double_buf =
          std::getenv("VIDEO_PLAYER_DOUBLE_BUFFER") != nullptr;
      shader_ = std::make_unique<nv12::Shader>(width_, height_, double_buf);
      if (!shader_->valid()) {
        // Neither the GLSL ES 3.00 nor the 1.00 program built (logged).
        shader_.reset();
        m_registrar->texture_registrar()->TextureClearCurrent();
        m_valid = false;
        return;
      }
      gl_texture_name_ = shader_->textureId;
      dmabuf_caps_ = dmabuf_probe::Query();
      {
        const char* env = std::getenv("VIDEO_PLAYER_DMABUF");
        const bool off = env != nullptr && std::string_view(env) == "0";
        // External first: the driver's conversion, one image a frame.
        // VIDEO_PLAYER_DMABUF_MODE=external or planes allows only that one.
        using dmabuf_import::Mode;
        std::vector<Mode> modes = {Mode::kExternal, Mode::kPlanes};
        if (const char* m = std::getenv("VIDEO_PLAYER_DMABUF_MODE")) {
          if (std::string_view(m) == "external") {
            modes = {Mode::kExternal};
          } else if (std::string_view(m) == "planes") {
            modes = {Mode::kPlanes};
          }
        }
        for (const Mode mode : modes) {
          if (off || dmabuf_import_ ||
              !dmabuf_import::Importer::Usable(dmabuf_caps_, mode)) {
            continue;
          }
          auto importer = std::make_unique<dmabuf_import::Importer>();
          if (importer->Init(mode, dmabuf_caps_)) {
            importer->SetPadding(pad_right_, pad_bottom_);
            dmabuf_import_ = std::move(importer);
          }
        }
        if (dmabuf_import_) {
          ihs::log::info("[VideoPlayer] dma-buf import: on ({})",
                         dmabuf_import::ModeName(dmabuf_import_->mode()));
        } else {
          ihs::log::info(
              "[VideoPlayer] dma-buf import: {}",
              off ? "off (VIDEO_PLAYER_DMABUF=0)" : "off (not supported here)");
        }
      }
      dmabuf_caps_ready_.store(true, std::memory_order_release);
      if (ShellTakesPerFrameGl()) {
        if (ConvertGroup* group = GetConvertGroup()) {
          gl_lease_ = std::make_shared<GlFrameLease>();
          gl_lease_->Publish(
              gl_texture_name_,
              {static_cast<uint32_t>(width_), static_cast<uint32_t>(height_)});
          convert_id_ = group->Join(
              {static_cast<uint32_t>(width_), static_cast<uint32_t>(height_)});
        }
      }
      m_registrar->texture_registrar()->TextureClearCurrent();
    }

    /// Setup GL Texture 2D
    m_descriptor.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
    m_descriptor.handle = &gl_texture_name_;
    m_descriptor.width = static_cast<size_t>(width_);
    m_descriptor.height = static_cast<size_t>(height_);
    m_descriptor.visible_width = static_cast<size_t>(width_);
    m_descriptor.visible_height = static_cast<size_t>(height_);
    m_descriptor.format = kFlutterDesktopPixelFormatRGBA8888;
    m_descriptor.release_callback = [](void* /* release_context */) {};
    m_descriptor.release_context = this;

    gpu_surface_texture_ = std::make_unique<flutter::GpuSurfaceTexture>(
        kFlutterDesktopGpuSurfaceTypeGlTexture2D,
        [&](size_t /* width */,
            size_t /* height */) -> const FlutterDesktopGpuSurfaceDescriptor* {
          return &m_descriptor;
        });

    if (gl_lease_) {
      // The registrar keeps a pointer into the variant and calls back for
      // every frame, so it stays alive until unregistration completes.
      gl_texture_ =
          std::make_shared<flutter::TextureVariant>(flutter::GpuSurfaceTexture(
              kFlutterDesktopGpuSurfaceTypeGlTexture2DPerFrame,
              [lease = gl_lease_.get()](size_t /* width */, size_t /* height */)
                  -> const FlutterDesktopGpuSurfaceDescriptor* {
                return lease->Acquire();
              }));
    }
    flutter::TextureVariant texture = *gpu_surface_texture_;
    // The id is the one the registrar returns, not the GL name: the driver
    // hands a name out again once its texture is deleted, and the Dart side
    // keeps state by id (#350).
    m_texture_id = m_registrar->texture_registrar()->RegisterTexture(
        gl_texture_ ? gl_texture_.get() : &texture);
    if (m_texture_id < 0) {
      ihs::log::error("[VideoPlayer] Texture registration failed");
      m_texture_id = 0;
      m_valid = false;
      return;
    }
    IHS_DEBUG("[VideoPlayer] Registered texture_id={} (GL name {})",
              m_texture_id, gl_texture_name_);
  } else {
    // Audio-only: synthesise a player ID outside the GL texture ID range.
    m_texture_id = g_audio_player_id_counter.fetch_add(1);
    IHS_DEBUG("[VideoPlayer] Audio-only player_id={}", m_texture_id);
  }

  /// Setup GST Pipeline

  context_ = g_main_context_get_thread_default();

  playbin_ = gst_element_factory_make("playbin", nullptr);
  if (!playbin_) {
    ihs::log::error("[VideoPlayer] Failed to create playbin element");
    m_valid = false;
    return;
  }
  // Owned by this player (released in Dispose), not floating.
  gst_object_ref_sink(playbin_);
  g_object_set(playbin_, "uri", uri_.c_str(), nullptr);

  if (!http_headers_.empty()) {
    GstStructure* extraHeaders = gst_structure_new_empty("extra-headers");
    for (const auto& [key, value] : http_headers_) {
      gst_structure_set(extraHeaders, key.c_str(), G_TYPE_STRING, value.c_str(),
                        nullptr);
      IHS_DEBUG("extra-header: {}:{}", key, value);
    }
    g_object_set(playbin_, "extra-headers", extraHeaders, nullptr);
    gst_structure_free(extraHeaders);
  }

  // Connect source-setup so we can configure souphttpsrc / rtspsrc as soon
  // as playbin instantiates the source element. The handler is safe across
  // source types because it probes for properties before setting them.
  source_setup_id_ =
      g_signal_connect(playbin_, "source-setup",
                       reinterpret_cast<GCallback>(OnSourceSetup), this);

  // Custom audio sink bin: audioconvert → audioresample → capsfilter → sink.
  // Even without app-level controls this improves codec/sample-rate
  // compatibility and is a prerequisite for channel/EQ work.
  if (GstElement* audio_bin = BuildAudioSinkBin()) {
    g_object_set(playbin_, "audio-sink", audio_bin, nullptr);
    audio_upgraded_ = true;
  } else {
    ihs::log::warn(
        "[VideoPlayer] No working audio sink; playing without sound");
    if (GstElement* fake = MakeSilentSink()) {
      g_object_set(playbin_, "audio-sink", fake, nullptr);
    }
  }

  gint flags = 0;
  g_object_get(playbin_, "flags", &flags, nullptr);
  // Always enable both AUDIO and VIDEO flags. For audio-only sources the
  // VIDEO flag is harmless (uridecodebin won't find a video pad), but
  // clearing it has been observed to leave playsink in a state where it
  // also refuses the audio pad ("1 pending" forever, then GST_FLOW_NOT_LINKED
  // on the source). Provide a fake video-sink below so playbin never tries
  // to instantiate autovideosink either.
  flags |= GST_PLAY_FLAG_VIDEO | GST_PLAY_FLAG_AUDIO;
  flags &= ~GST_PLAY_FLAG_TEXT;
  // The video sink bin converts itself (v4l2convert, videoconvert), and it
  // can take some formats in place (see OnSinkCaps).  playsink's own
  // converter in front of it would convert those on the CPU first; soft
  // colorbalance would insert it again.
  flags |= GST_PLAY_FLAG_NATIVE_VIDEO;
  flags &= ~GST_PLAY_FLAG_SOFT_COLORBALANCE;
  g_object_set(playbin_, "flags", flags, nullptr);

  // Audio-only: install a bare fakesink as video-sink so playbin never
  // instantiates its autovideosink default. Without this, playbin's
  // playsink will refuse to link the audio pad on headless / embedded
  // contexts where autovideosink can't grab a real display surface.
  if (!has_video_) {
    GstElement* fake_video = gst_element_factory_make("fakesink", "fake-video");
    if (fake_video) {
      g_object_set(fake_video, "sync", TRUE, "async", FALSE, nullptr);
      g_object_set(playbin_, "video-sink", fake_video, nullptr);
    }
  }

  int connection_speed = 10000;
  if (const char* env = std::getenv("VIDEO_PLAYER_CONNECTION_SPEED")) {
    char* end = nullptr;
    const long val = std::strtol(env, &end, 10);
    if (end != env && val > 0 && val <= INT_MAX) {
      connection_speed = static_cast<int>(val);
    }
  }
  g_object_set(playbin_, "connection-speed", connection_speed, nullptr);
  g_object_set(playbin_, "volume", volume_, nullptr);

  // Buffer tuning (Phase 2). Defaults are GStreamer's; only override on
  // explicit env vars to keep behaviour stable for unconstrained targets.
  if (const char* env = std::getenv("VIDEO_PLAYER_BUFFER_SIZE")) {
    char* end = nullptr;
    const long val = std::strtol(env, &end, 10);
    if (end != env && val > 0) {
      g_object_set(playbin_, "buffer-size", static_cast<int>(val), nullptr);
    }
  }
  if (const char* env = std::getenv("VIDEO_PLAYER_BUFFER_DURATION")) {
    char* end = nullptr;
    const long long val = std::strtoll(env, &end, 10);
    if (end != env && val > 0) {
      g_object_set(playbin_, "buffer-duration",
                   static_cast<gint64>(val) * GST_SECOND, nullptr);
    }
  }

  if (has_video_) {
    sink_ = gst_element_factory_make("fakesink", nullptr);
    if (!sink_) {
      ihs::log::error("[VideoPlayer] Failed to create fakesink element");
      m_valid = false;
      return;
    }
    g_object_set(sink_, "sync", TRUE, nullptr);
    g_object_set(sink_, "signal-handoffs", TRUE, nullptr);
    g_object_set(sink_, "can-activate-pull", TRUE, nullptr);
    handoff_handler_id_ = g_signal_connect(
        sink_, "handoff", reinterpret_cast<GCallback>(handoff_handler), this);
    // A seek while paused: the new frame only prerolls.
    preroll_handler_id_ =
        g_signal_connect(sink_, "preroll-handoff",
                         reinterpret_cast<GCallback>(handoff_handler), this);

    video_convert_ = gst_element_factory_make("videoconvert", nullptr);
    if (!video_convert_) {
      ihs::log::error("[VideoPlayer] Failed to create videoconvert element");
      m_valid = false;
      return;
    }

    GstCaps* caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING,
                                        kFrameFormat, nullptr);

    // A V4L2 memory-to-memory converter (the ISP on a Raspberry Pi, for one)
    // converts to NV12 in hardware.  Without it videoconvert does the
    // conversion on the CPU: 720p I420 tops out near 34 fps on a Pi 4.
    // Whether it stays in the path is decided on the first caps; see
    // OnSinkCaps.  VIDEO_PLAYER_HW_CONVERT=0 leaves it out.
    const char* hw_env = std::getenv("VIDEO_PLAYER_HW_CONVERT");
    if (!hw_env || std::string_view(hw_env) != "0") {
      hw_convert_ = gst_element_factory_make("v4l2convert", nullptr);
    }
    // READY opens the device.  Some take one user at a time (an i.MX ISI), and
    // a v4l2convert that cannot open its own fails the whole pipeline: the
    // second of two videos did not play.
    if (hw_convert_ && gst_element_set_state(hw_convert_, GST_STATE_READY) ==
                           GST_STATE_CHANGE_FAILURE) {
      ihs::log::info(
          "[VideoPlayer] v4l2convert cannot open its device; going without");
      gst_element_set_state(hw_convert_, GST_STATE_NULL);
      gst_object_unref(hw_convert_);
      hw_convert_ = nullptr;
    }

    video_scale_ = gst_element_factory_make("videoscale", nullptr);
    if (!video_scale_) {
      ihs::log::error("[VideoPlayer] Failed to create videoscale element");
      m_valid = false;
      return;
    }
    frame_filter_ = gst_element_factory_make("capsfilter", nullptr);
    if (!frame_filter_) {
      ihs::log::error("[VideoPlayer] Failed to create capsfilter element");
      gst_caps_unref(caps);
      m_valid = false;
      return;
    }
    // Phase 2: scaling algorithm via env var. 1=bilinear (default).
    int scale_method = 1;
    if (const char* env = std::getenv("VIDEO_PLAYER_SCALE_METHOD")) {
      char* end = nullptr;
      const long v = std::strtol(env, &end, 10);
      if (end != env && v >= 0 && v <= 9)
        scale_method = static_cast<int>(v);
    }
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(video_scale_),
                                     "method")) {
      g_object_set(video_scale_, "method", scale_method, nullptr);
    }

    // The size of the decoder's frames, so that one with padding passes as
    // it is: scaled to the picture's size, the padding would be drawn.
    GstCaps* scale = gst_caps_new_simple(
        "video/x-raw", "width", G_TYPE_INT, width_ + pad_right_, "height",
        G_TYPE_INT, height_ + pad_bottom_, nullptr);

    pipeline_ = gst_bin_new(nullptr);

    gst_bin_add_many(GST_BIN(pipeline_), video_convert_, video_scale_, sink_,
                     nullptr);

    GstElement* head = video_convert_;
    if (hw_convert_) {
      gst_bin_add(GST_BIN(pipeline_), hw_convert_);
      if (gst_element_link_filtered(hw_convert_, video_convert_, caps)) {
        head = hw_convert_;
      } else {
        ihs::log::warn(
            "[VideoPlayer] Failed to link v4l2convert; converting on the CPU");
        gst_element_set_state(hw_convert_, GST_STATE_NULL);
        gst_bin_remove(GST_BIN(pipeline_), hw_convert_);
        hw_convert_ = nullptr;
      }
    }

    g_object_set(frame_filter_, "caps", caps, nullptr);
    gst_bin_add(GST_BIN(pipeline_), frame_filter_);
    gst_caps_unref(caps);

    GstPad* convert_sink = gst_element_get_static_pad(video_convert_, "sink");
    gst_pad_add_probe(convert_sink, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                      OnConvertCaps, this, nullptr);
    gst_object_unref(convert_sink);
    GstPad* frame_pad = gst_element_get_static_pad(sink_, "sink");
    gst_pad_add_probe(frame_pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                      OnFrameCaps, this, nullptr);
    gst_pad_add_probe(frame_pad, GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM,
                      OnFrameAllocation, this, nullptr);
    gst_object_unref(frame_pad);
    if (!gst_element_link_many(video_convert_, frame_filter_, video_scale_,
                               nullptr)) {
      ihs::log::error(
          "[VideoPlayer] Failed to link videoconvert with videoscale");
    }

    size_filter_ = gst_element_factory_make("capsfilter", nullptr);
    if (size_filter_) {
      g_object_set(size_filter_, "caps", scale, nullptr);
      gst_bin_add(GST_BIN(pipeline_), size_filter_);
    }
    if (!size_filter_ ||
        !gst_element_link_many(video_scale_, size_filter_, sink_, nullptr)) {
      ihs::log::error("[VideoPlayer] Failed to link videoscale with fakesink");
    }
    gst_caps_unref(scale);

    // Ghost pad so playbin can link its decoded output into this bin
    GstPad* pad = gst_element_get_static_pad(head, "sink");
    GstPad* ghost_pad = gst_ghost_pad_new("sink", pad);
    gst_pad_set_active(ghost_pad, TRUE);
    gst_element_add_pad(pipeline_, ghost_pad);
    gst_pad_add_probe(ghost_pad, GST_PAD_PROBE_TYPE_BUFFER, OnFirstBuffer, this,
                      nullptr);
    gst_object_unref(pad);
    gst_pad_add_probe(
        ghost_pad,
        static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM |
                                     GST_PAD_PROBE_TYPE_PULL),
        OnSinkCapsQuery, this, nullptr);
    // Without v4l2convert too: some formats go straight to the sink.
    gst_pad_add_probe(ghost_pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM,
                      OnSinkCaps, this, nullptr);

    g_object_set(playbin_, "video-sink", pipeline_, nullptr);
  }

  bus_ = gst_element_get_bus(playbin_);
  // Kept (bus_source_) so Dispose can destroy it: attached, the source holds
  // the bus, and the bus its GstPoll socket pair, for as long as context_
  // lives.
  GSource* bus_source = gst_bus_create_watch(bus_);
  // GstBus source dispatch calls the callback with (GstBus*, GstMessage*,
  // gpointer) arguments matching gst_bus_async_signal_func's signature.
  // Cast through void* to avoid -Wcast-function-type-mismatch.
  g_source_set_callback(bus_source,
                        reinterpret_cast<GSourceFunc>(
                            reinterpret_cast<void*>(gst_bus_async_signal_func)),
                        nullptr, nullptr);
  g_source_attach(bus_source, context_);
  bus_source_ = bus_source;
  on_bus_msg_id_ = g_signal_connect(
      bus_, "message", reinterpret_cast<GCallback>(OnBusMessage), this);
}

VideoPlayer::~VideoPlayer() {
  ReleaseOnPlatform();
  ReleasePipeline();
}

void VideoPlayer::Dispose(std::unique_ptr<VideoPlayer> player) {
  if (!player) {
    return;
  }
  IHS_DEBUG("[VideoPlayer] Dispose");
  player->ReleaseOnPlatform();
  if (player->bus_source_ == nullptr) {
    // No bus watch, so nothing of this player runs on context_.
    return;
  }
  // g_source_remove() and g_signal_handler_disconnect() do not wait for a
  // callback already running, so the pipeline is released where the bus watch
  // and the audio monitor run: once this runs, none of them is running, and
  // releasing them here keeps any from starting.  Called with context_ free,
  // GLib may run it at once on this thread, which is as safe: the context is
  // held for it.
  GMainContext* context = player->context_;
  g_main_context_invoke_full(
      context, G_PRIORITY_DEFAULT,
      [](gpointer data) -> gboolean {
        delete static_cast<VideoPlayer*>(data);
        return G_SOURCE_REMOVE;
      },
      player.release(), nullptr);
}

void VideoPlayer::ReleaseOnPlatform() {
  m_valid = false;
  is_initialized_ = false;
  if (released_on_platform_) {
    return;
  }
  released_on_platform_ = true;

  // The stream handler's callbacks use this player; a listen or cancel from
  // Dart after it is gone must find no handler.
  if (event_channel_) {
    event_channel_->SetStreamHandler(nullptr);
    event_channel_ = nullptr;
  }

  std::lock_guard buffer_lock(buffer_mutex_);

  if (sink_ && handoff_handler_id_) {
    g_signal_handler_disconnect(G_OBJECT(sink_), handoff_handler_id_);
    g_signal_handler_disconnect(G_OBJECT(sink_), preroll_handler_id_);
    handoff_handler_id_ = preroll_handler_id_ = 0;
  }
  if (playbin_ && source_setup_id_) {
    g_signal_handler_disconnect(G_OBJECT(playbin_), source_setup_id_);
    source_setup_id_ = 0;
  }

  // Stops the streaming threads, so no handoff is using the shader or the
  // ring below.  A bus message still being handled may set the state again;
  // ReleasePipeline stops it for good.
  if (playbin_) {
    gst_element_set_state(playbin_, GST_STATE_NULL);
  }

  if (has_video_) {
    // Ensure no in-flight handoff callback is using the shader
    std::lock_guard gst_lock(gst_mutex_);
    if (convert_id_ != 0) {
      GetConvertGroup()->Leave(convert_id_, NowMs());
      convert_id_ = 0;
    }
    if (shader_) {
      std::lock_guard ctx_lock(g_texture_context_mutex);
      // Before any texture goes, so the engine is not given a deleted one.
      const std::vector<uint32_t> published =
          gl_lease_ ? gl_lease_->Stop() : std::vector<uint32_t>{};
      if (m_registrar->texture_registrar()->TextureMakeCurrent()) {
        if (dmabuf_import_) {
          dmabuf_import_->Clear();
          dmabuf_import_.reset();
        }
        for (const GLuint name : published) {
          if (name != shader_->textureId) {  // the shader deletes that one
            glDeleteTextures(1, &name);
          }
        }
        shader_.reset();
        m_registrar->texture_registrar()->TextureClearCurrent();
      } else {
        // As for the shader: the images go with the context.
        if (dmabuf_import_) {
          dmabuf_import_->Abandon();
        }
        [[maybe_unused]] const dmabuf_import::Importer* abandoned_import =
            dmabuf_import_.release();
        // No context (the shell is shutting down): skip the GL deletes; the
        // objects go with the context.  Release the Shader without running
        // its destructor, which would issue them anyway; its few bytes leak
        // once, at shutdown.
        [[maybe_unused]] const nv12::Shader* abandoned = shader_.release();
      }
    }
  }

  if (has_video_ && vk_texture_ && m_texture_id < 0) {
    // Registration failed (a constructor that returned early): the engine
    // never had the texture.
    std::lock_guard gst_lock(gst_mutex_);
    vk_texture_.reset();
    vk_ring_.reset();
  } else if (has_video_ && vk_texture_) {
    // No handoff may be using the ring while it is handed off.
    std::lock_guard gst_lock(gst_mutex_);
    // The engine may still be sampling an image.  The completion runs once
    // it has released every frame; the ring and the variant stay alive until
    // then, owned by the callback.
    IHS_DEBUG("[VideoPlayer] Unregistering Vulkan texture_id={}", m_texture_id);
    m_registrar->texture_registrar()->UnregisterTexture(
        m_texture_id, [ring = std::move(vk_ring_),
                       texture = std::move(vk_texture_)]() mutable {
          ring.reset();
          texture.reset();
        });
    m_texture_id = 0;
  } else if (has_video_ && m_texture_id != 0) {
    IHS_DEBUG("[VideoPlayer] Unregistering texture_id={}", m_texture_id);
    if (gl_texture_) {
      // As for the Vulkan texture: the callback owns both until the engine
      // has given back every frame.
      m_registrar->texture_registrar()->UnregisterTexture(
          m_texture_id, [lease = std::move(gl_lease_),
                         texture = std::move(gl_texture_)]() mutable {
            texture.reset();
            lease.reset();
          });
    } else {
      m_registrar->texture_registrar()->UnregisterTexture(m_texture_id);
    }
    m_texture_id = 0;
  }
}

void VideoPlayer::ReleasePipeline() {
  if (released_pipeline_) {
    return;
  }
  released_pipeline_ = true;

  StopAudioMonitor();

  // Release the pipeline. The bus watch attached to the (long-lived) main
  // context held the bus, and nothing released playbin_ at all: every
  // disposed player kept its whole pipeline, its bus and the bus's GstPoll
  // socket pair.
  StopAudioStallCheck();
  {
    std::lock_guard lock(settings_mutex_);
    if (settings_source_) {
      g_source_destroy(settings_source_);
      g_source_unref(settings_source_);
      settings_source_ = nullptr;
    }
  }
  if (bus_source_) {
    g_source_destroy(bus_source_);
    g_source_unref(bus_source_);
    bus_source_ = nullptr;
  }
  if (bus_) {
    if (on_bus_msg_id_) {
      g_signal_handler_disconnect(G_OBJECT(bus_), on_bus_msg_id_);
      on_bus_msg_id_ = 0;
    }
    gst_object_unref(bus_);
    bus_ = nullptr;
  }
  if (scale_src_ != nullptr) {
    gst_object_unref(scale_src_);
    scale_src_ = nullptr;
  }
  // A constructor that failed part way leaves the video elements it had made
  // but not yet handed on still floating: no bin, and so nothing else, will
  // release them.  Checked before the pipeline goes, since an element it owns
  // goes with it.  The children go first, then the bin holding the rest.
  for (GstElement** e : {&sink_, &hw_convert_, &video_convert_, &video_scale_,
                         &frame_filter_, &pipeline_}) {
    if (*e != nullptr && g_object_is_floating(*e)) {
      gst_element_set_state(*e, GST_STATE_NULL);  // v4l2convert is READY
      gst_object_unref(*e);
      *e = nullptr;
    }
  }
  if (playbin_) {
    gst_element_set_state(playbin_, GST_STATE_NULL);
    gst_object_unref(playbin_);
    playbin_ = nullptr;
  }
  // The rest went with the pipeline that owned them.
  sink_ = hw_convert_ = video_convert_ = video_scale_ = pipeline_ = nullptr;
  audio_bin_ = audio_convert_ = audio_resample_ = audio_scaletempo_ = nullptr;
  audio_capsfilter_ = equalizer_ = frame_filter_ = size_filter_ = nullptr;

  {
    std::lock_guard event_lock(event_mutex_);
    event_sink_ = nullptr;
  }
}

void VideoPlayer::SetLooping(const bool isLooping) {
  IHS_DEBUG("[VideoPlayer] SetLooping: {}", is_looping_.load());
  is_looping_ = isLooping;
}

void VideoPlayer::SetVolume(const double volume) {
  IHS_DEBUG("[VideoPlayer] SetVolume: {}", volume);
  volume_ = volume;
  g_object_set(playbin_, "volume", volume, nullptr);
}

void VideoPlayer::SetPlaybackSpeed(const double playbackSpeed) {
  // Store the desired rate so it can be applied when the pipeline is ready
  pending_rate_.store(playbackSpeed);

  // Seek events require the pipeline to be in PAUSED or PLAYING state
  GstState state;
  gst_element_get_state(playbin_, &state, nullptr, 0);
  if (state < GST_STATE_PAUSED) {
    IHS_DEBUG(
        "[VideoPlayer] Deferring playback speed {} until pipeline is ready",
        playbackSpeed);
    return;
  }

  ApplyPlaybackSpeed();
}

void VideoPlayer::Play() {
  // Stored before is_buffering_ is read.  The bus clears that before it reads
  // the target, so one of the two starts playback.
  target_state_ = GST_STATE_PLAYING;
  if (is_buffering_ && !is_live_) {
    IHS_DEBUG("[VideoPlayer] Buffering; playing once that is done");
    return;
  }
  const GstStateChangeReturn ret =
      gst_element_set_state(playbin_, GST_STATE_PLAYING);
  if (ret == GST_STATE_CHANGE_FAILURE) {
    ihs::log::error("[VideoPlayer] Failed to set state GST_STATE_PLAYING.");
  } else if (ret == GST_STATE_CHANGE_NO_PREROLL) {
    is_live_ = TRUE;
    IHS_DEBUG("[VideoPlayer] Pipeline is live");
  }
}

void VideoPlayer::Pause() {
  // The state it is in now, without waiting for a change in progress: this
  // is the platform thread, and a seek into data that has not arrived can
  // take as long as the network does.
  GstState state;
  gst_element_get_state(playbin_, &state, nullptr, 0);
  if (state != GST_STATE_NULL) {
    target_state_ = GST_STATE_PAUSED;
    const GstStateChangeReturn ret =
        gst_element_set_state(playbin_, GST_STATE_PAUSED);
    if (ret == GST_STATE_CHANGE_FAILURE) {
      const auto sink = CurrentEventSink();
      if (sink) {
        sink->Error("[VideoPlayer] Unable to Pause Transport.");
      }
      return;
    }
    IHS_DEBUG("[VideoPlayer] Transport Paused.");
  }
}

int64_t VideoPlayer::GetPosition() {
  {
    std::lock_guard lock(restart_mutex_);
    if (restart_position_ >= 0) {
      return restart_position_ / GST_MSECOND;
    }
    if (next_seek_ >= 0) {
      return next_seek_ / GST_MSECOND;
    }
  }
  gint64 pos = 0;
  if (gst_element_query_position(playbin_, GST_FORMAT_TIME, &pos)) {
    position_ = pos;
    IHS_TRACE("[VideoPlayer] Position: {}", pos);
  }
  const gint64 current = position_.load();
  return current >= 0 ? current / GST_MSECOND : 0;
}

void VideoPlayer::SendBufferingUpdate() {
  const auto sink = CurrentEventSink();
  if (!sink) {
    return;
  }
  auto values = flutter::EncodableList();

  GstQuery* query = gst_query_new_buffering(GST_FORMAT_TIME);
  if (gst_element_query(playbin_, query)) {
    const guint n_ranges = gst_query_get_n_buffering_ranges(query);
    for (guint i = 0; i < n_ranges; i++) {
      gint64 start = 0, stop = 0;
      if (gst_query_parse_nth_buffering_range(query, i, &start, &stop)) {
        values.emplace_back(
            std::in_place_type<flutter::EncodableList>,
            flutter::EncodableList{
                flutter::EncodableValue(std::in_place_type<int64_t>,
                                        start / GST_MSECOND),
                flutter::EncodableValue(std::in_place_type<int64_t>,
                                        stop / GST_MSECOND)});
      }
    }
  }
  gst_query_unref(query);

  auto res = flutter::EncodableMap(
      {{flutter::EncodableValue("event"),
        flutter::EncodableValue("bufferingUpdate")},
       {flutter::EncodableValue("values"),
        flutter::EncodableValue(std::in_place_type<flutter::EncodableList>,
                                std::move(values))}});
  sink->Success(flutter::EncodableValue(
      std::in_place_type<flutter::EncodableMap>, std::move(res)));
}

void VideoPlayer::SeekTo(const int64_t seek) {
  const gint64 position = seek * GST_MSECOND;
  IHS_DEBUG("[VideoPlayer] SeekTo: {} -> {}", seek, position);

  {
    std::lock_guard lock(restart_mutex_);
    if (restart_position_ >= 0) {
      restart_position_ = position;  // where Restart goes on from
      return;
    }
    // Let a seek in progress finish, so that dragging a progress bar shows
    // pictures along the way: when key frames are far apart, the next seek
    // would stop each one before its picture.  Loading from a network may take
    // long, and is not waited for.
    const gint64 now = g_get_monotonic_time();
    if (!is_buffering_ && now - seek_started_ < 2 * G_USEC_PER_SEC &&
        gst_element_get_state(playbin_, nullptr, nullptr, 0) ==
            GST_STATE_CHANGE_ASYNC) {
      next_seek_ = position;
      return;
    }
    next_seek_ = -1;
    seek_started_ = now;
  }
  Seek(position);
}

void VideoPlayer::OnAsyncDone() {
  gint64 position = -1;
  {
    std::lock_guard lock(restart_mutex_);
    if (next_seek_ < 0 || restart_position_ >= 0) {
      return;
    }
    position = std::exchange(next_seek_, -1);
    seek_started_ = g_get_monotonic_time();
  }
  Seek(position);
}

void VideoPlayer::Seek(const gint64 position) {
  // Exact: the key frame before it can be seconds early.  Sets the speed as
  // well, which a seek resets.
  const Seekable seekable = SourceSeekable(playbin_);
  if (seekable == Seekable::kNo) {
    // A live source: there is nowhere else to go, and nothing has failed.
    IHS_DEBUG("[VideoPlayer] Seek to {} ignored: the source cannot seek",
              position);
    ApplyPlaybackSpeed();
    return;
  }
  const double pending = pending_rate_.load();
  const double rate = pending > 0 ? pending : 1.0;
  if (gst_element_seek(playbin_, rate, GST_FORMAT_TIME,
                       static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH |
                                                 GST_SEEK_FLAG_ACCURATE),
                       GST_SEEK_TYPE_SET, position, GST_SEEK_TYPE_NONE,
                       static_cast<gint64>(GST_CLOCK_TIME_NONE))) {
    rate_.store(rate);
  } else if (seekable == Seekable::kUnknown && is_live_) {
    // A live source that is not playing yet, which is when it would have
    // said that it cannot seek.
    IHS_DEBUG("[VideoPlayer] Seek to {} refused by a live source", position);
  } else {
    ihs::log::error("[VideoPlayer] Seek Failed");
  }
  gint64 pos = 0;
  if (!gst_element_query_position(playbin_, GST_FORMAT_TIME, &pos)) {
    pos = position;
  }
  position_ = pos;
  IHS_DEBUG("[VideoPlayer] Seek: {} -> {}", position, pos);

  ApplyPlaybackSpeed();  // reverse, if that is set
}

bool VideoPlayer::IsValid() {
  return m_valid;
}

void VideoPlayer::Init(flutter::BinaryMessenger* messenger) {
  if (is_initialized_) {
    return;
  }

  IHS_DEBUG("[VideoPlayer] Init");
  event_channel_ = std::make_unique<flutter::EventChannel<>>(
      messenger,
      std::string("flutter.io/videoPlayer/videoEvents") +
          std::to_string(m_texture_id),
      &flutter::StandardMethodCodec::GetInstance());

  event_channel_->SetStreamHandler(
      std::make_unique<flutter::StreamHandlerFunctions<>>(
          [this](const flutter::EncodableValue* /* arguments */,
                 std::unique_ptr<flutter::EventSink<>>&& events)
              -> std::unique_ptr<flutter::StreamHandlerError<>> {
            // Init starts the pipeline before Dart listens, so it may already
            // be ready, or have failed, with nobody to tell.
            bool ready = false;
            std::string error;
            {
              std::lock_guard event_lock(event_mutex_);
              event_sink_ = std::move(events);
              ready = ready_;
              reported_ready_ = ready;
              error.swap(pending_error_);
            }
            if (ready) {
              SendInitialized();
              SendMediaInfo();
            }
            if (!error.empty()) {
              if (const auto sink = CurrentEventSink()) {
                sink->Error("VideoPlayerError", error);
              }
            }
            return nullptr;
          },
          [this](const flutter::EncodableValue* /* arguments */)
              -> std::unique_ptr<flutter::StreamHandlerError<>> {
            std::lock_guard event_lock(event_mutex_);
            event_sink_ = nullptr;
            return nullptr;
          }));

  // Load the first frame and report the player ready with it.  An app waits
  // for initialize() before it calls play(), so this cannot wait for Play.
  const GstStateChangeReturn ret =
      gst_element_set_state(playbin_, GST_STATE_PAUSED);
  if (ret == GST_STATE_CHANGE_FAILURE) {
    ihs::log::error("[VideoPlayer] Failed to set state GST_STATE_PAUSED.");
    ReportError(kLoadFailed);
  } else if (ret == GST_STATE_CHANGE_NO_PREROLL) {
    is_live_ = TRUE;
    IHS_DEBUG("[VideoPlayer] Pipeline is live");
  }
}

void VideoPlayer::ReportReady() {
  {
    std::lock_guard event_lock(event_mutex_);
    ready_ = true;
    // Without a sink, the listen handler reports it.  video_player throws on
    // a second one.
    if (!event_sink_ || reported_ready_) {
      return;
    }
    reported_ready_ = true;
  }
  SendInitialized();
}

void VideoPlayer::ReportError(const std::string& message) {
  std::shared_ptr<flutter::EventSink<>> sink;
  {
    std::lock_guard event_lock(event_mutex_);
    sink = event_sink_;
    if (!sink) {
      // The first error is the cause; later ones follow from it.  The bus
      // says more than kLoadFailed does.
      if (pending_error_.empty() || pending_error_ == kLoadFailed) {
        pending_error_ = message;
      }
      return;
    }
  }
  sink->Error("VideoPlayerError", message);
}

void VideoPlayer::SendMediaInfo() {
  SendMediaMetadata();
  if (!initial_album_art_.empty()) {
    SendAlbumArt(initial_album_art_, initial_album_art_mime_);
  }
  SendAudioInfo();
}

void VideoPlayer::OnPrerolled() {
  GstSample* sample = nullptr;
  if (has_video_) {
    g_object_get(sink_, "last-sample", &sample, nullptr);
  }
  // A live source has no frame until it plays; its size is known.
  if (sample) {
    prepare(this);
    is_initialized_ = true;
    DrawFrame(this, gst_sample_get_buffer(sample));
    gst_sample_unref(sample);
  }
  ReportReady();
}

void VideoPlayer::SetBuffering(const bool buffering) {
  const auto sink = CurrentEventSink();
  if (sink) {
    IHS_DEBUG("[VideoPlayer] SetBuffering: {}", buffering);
    auto res = flutter::EncodableMap(
        {{flutter::EncodableValue("event"),
          flutter::EncodableValue(buffering ? "bufferingStart"
                                            : "bufferingEnd")}});
    sink->Success(flutter::EncodableValue(
        std::in_place_type<flutter::EncodableMap>, std::move(res)));
  }
}

void VideoPlayer::ApplyPlaybackSpeed() {
  const double pending = pending_rate_.load();
  if (pending == rate_.load()) {
    return;
  }

  {
    std::lock_guard lock(restart_mutex_);
    if (restart_position_ >= 0) {
      return;  // applied on PLAYING
    }
    if (next_seek_ >= 0) {
      return;  // applied by that seek
    }
  }

  const auto playbackSpeed = pending;
  const Seekable seekable = SourceSeekable(playbin_);
  if (seekable == Seekable::kUnknown && is_live_) {
    // A live source says whether it can seek once it plays, and video_player
    // sets the speed right after play().  Applied when PLAYING is reached.
    return;
  }
  if (seekable == Seekable::kNo) {
    // Speed is set with a seek, which a live source refuses.  It plays at
    // 1.0, so that much is already so; video_player asks for it on every
    // play().  Recorded either way, so the request is not sent again.
    if (playbackSpeed != 1.0) {
      ihs::log::warn(
          "[VideoPlayer] Playback speed {} ignored: the source cannot seek",
          playbackSpeed);
    }
    rate_.store(playbackSpeed);
    return;
  }
  gint64 pos = 0;
  if (!gst_element_query_position(playbin_, GST_FORMAT_TIME, &pos)) {
    pos = position_.load();
  }
  // Canonical rate-only seek: SET start at the current position, NONE for
  // the stop. Earlier we passed END/0 for the stop which on some sinks
  // collapses the segment to zero length and silently squashes the rate
  // change.
  GstEvent* seek_event = nullptr;
  if (playbackSpeed > 0) {
    seek_event = gst_event_new_seek(
        playbackSpeed, GST_FORMAT_TIME,
        static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
        GST_SEEK_TYPE_SET, pos, GST_SEEK_TYPE_NONE,
        static_cast<gint64>(GST_CLOCK_TIME_NONE));
  } else {
    // Reverse playback: walk from start to the current position.
    seek_event = gst_event_new_seek(
        playbackSpeed, GST_FORMAT_TIME,
        static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
        GST_SEEK_TYPE_SET, 0, GST_SEEK_TYPE_SET, pos);
  }

  if (!gst_element_send_event(playbin_, seek_event)) {
    ihs::log::error("[VideoPlayer] Failed to set playback speed: {}",
                    playbackSpeed);
    return;
  }
  rate_.store(playbackSpeed);
  IHS_DEBUG("[VideoPlayer] Playback speed -> {}", playbackSpeed);
}

void VideoPlayer::StartAudioMonitor() {
  if (udev_mon_)
    return;  // already running

  udev_ = udev_new();
  if (!udev_)
    return;

  udev_mon_ = udev_monitor_new_from_netlink(udev_, "udev");
  if (!udev_mon_) {
    udev_unref(udev_);
    udev_ = nullptr;
    return;
  }

  udev_monitor_filter_add_match_subsystem_devtype(udev_mon_, "sound", nullptr);
  udev_monitor_enable_receiving(udev_mon_);

  int fd = udev_monitor_get_fd(udev_mon_);
  udev_channel_ = g_io_channel_unix_new(fd);
  udev_watch_id_ = g_io_add_watch(udev_channel_, G_IO_IN, OnUdevEvent, this);

  IHS_DEBUG("[VideoPlayer] Audio hotplug monitor started");
}

void VideoPlayer::ScheduleAudioUpgrade() {
  // The id is tracked so StopAudioMonitor can cancel it if Dispose runs first.
  if (audio_upgraded_ || audio_upgrade_idle_id_) {
    return;
  }
  GSource* idle = g_idle_source_new();
  g_source_set_callback(idle, OnAudioUpgrade, this, nullptr);
  audio_upgrade_idle_id_ = g_source_attach(idle, context_);
  g_source_unref(idle);
}

void VideoPlayer::StopAudioMonitor() {
  // Cancel any pending OnAudioUpgrade idle source first so it can't fire
  // on a half-torn-down player.
  if (audio_upgrade_idle_id_) {
    g_source_remove(audio_upgrade_idle_id_);
    audio_upgrade_idle_id_ = 0;
  }
  if (udev_watch_id_) {
    g_source_remove(udev_watch_id_);
    udev_watch_id_ = 0;
  }
  if (udev_channel_) {
    g_io_channel_unref(udev_channel_);
    udev_channel_ = nullptr;
  }
  if (udev_mon_) {
    udev_monitor_unref(udev_mon_);
    udev_mon_ = nullptr;
  }
  if (udev_) {
    udev_unref(udev_);
    udev_ = nullptr;
  }
}

gboolean VideoPlayer::OnUdevEvent(GIOChannel* /*channel*/,
                                  GIOCondition /*cond*/,
                                  gpointer user_data) {
  auto* self = static_cast<VideoPlayer*>(user_data);
  struct udev_device* dev = udev_monitor_receive_device(self->udev_mon_);
  if (!dev)
    return G_SOURCE_CONTINUE;

  const char* action = udev_device_get_action(dev);
  const char* sysname = udev_device_get_sysname(dev);

  if (action && sysname && strcmp(action, "add") == 0 &&
      strncmp(sysname, "pcmC", 4) == 0) {
    IHS_DEBUG("[VideoPlayer] Audio device hotplugged: {}", sysname);
    audio_sink::NoteLocalUnusable(false);
    // On an idle callback, to avoid reentrancy.
    self->ScheduleAudioUpgrade();
  }

  udev_device_unref(dev);
  return G_SOURCE_CONTINUE;
}

gboolean VideoPlayer::OnAudioUpgrade(gpointer user_data) {
  auto* self = static_cast<VideoPlayer*>(user_data);
  // Clear the tracked source id first — once we return REMOVE, the
  // GSource is gone, and StopAudioMonitor must not call g_source_remove
  // on a stale id.
  self->audio_upgrade_idle_id_ = 0;
  if (self->audio_upgraded_ || !self->m_valid) {
    return G_SOURCE_REMOVE;
  }

  gint n_audio = 0;
  g_object_get(self->playbin_, "n-audio", &n_audio, nullptr);
  if (n_audio < 1) {
    return G_SOURCE_REMOVE;  // nothing to hear
  }

  GstElement* audio_bin = self->BuildAudioSinkBin();
  if (!audio_bin) {
    return G_SOURCE_REMOVE;  // tried again on the next Play, loop or hotplug
  }

  IHS_DEBUG("[VideoPlayer] Audio upgrade: swapping to real audio sink");
  self->audio_upgraded_ = true;
  self->StopAudioMonitor();
  // playbin takes a new audio-sink in READY.
  self->Restart(
      [&] { g_object_set(self->playbin_, "audio-sink", audio_bin, nullptr); });
  IHS_DEBUG("[VideoPlayer] Audio upgrade: done");
  return G_SOURCE_REMOVE;
}

void VideoPlayer::Restart(const std::function<void()>& change) {
  gint64 position = 0;
  if (!is_live_) {
    if (!gst_element_query_position(playbin_, GST_FORMAT_TIME, &position)) {
      position = position_.load();
    }
    std::lock_guard lock(restart_mutex_);
    if (next_seek_ >= 0) {
      position = std::exchange(next_seek_, -1);
    }
    restart_position_ = std::max<gint64>(position, 0);
  }
  // READY resets the segment rate; invalidate the cache so the next PLAYING
  // transition re-applies pending_rate_.
  rate_.store(-2.0);
  gst_element_set_state(playbin_, GST_STATE_READY);
  gst_element_get_state(playbin_, nullptr, nullptr, 2 * GST_SECOND);

  change();

  for (bool paused = false; !is_live_;) {
    {
      std::lock_guard lock(restart_mutex_);
      if (restart_position_ == (paused ? position : 0)) {
        restart_position_ = -1;
        break;
      }
      position = restart_position_;
    }
    if (!paused) {
      paused = true;
      skip_frames_ = true;  // the first one, which is not where we were
      gst_element_set_state(playbin_, GST_STATE_PAUSED);
      gst_element_get_state(playbin_, nullptr, nullptr, 2 * GST_SECOND);
      skip_frames_ = false;
    }
    gst_element_seek_simple(
        playbin_, GST_FORMAT_TIME,
        static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE),
        position);
    // Until then the position reads 0.
    gst_element_get_state(playbin_, nullptr, nullptr, 2 * GST_SECOND);
  }
  gst_element_set_state(playbin_, target_state_.load());
}

void VideoPlayer::Redraw() {
  // A seek in progress may have drawn its frame already.
  gst_element_get_state(playbin_, nullptr, nullptr, 2 * GST_SECOND);
  GstSample* sample = nullptr;
  if (!is_live_) {
    g_object_get(sink_, "last-sample", &sample, nullptr);
  }
  if (!sample) {
    return;
  }
  // The frame on screen, rather than the position, which can be in the frame
  // before it.
  const GstBuffer* buffer = gst_sample_get_buffer(sample);
  const guint64 time = gst_segment_to_stream_time(
      gst_sample_get_segment(sample), GST_FORMAT_TIME, GST_BUFFER_PTS(buffer));
  gst_sample_unref(sample);
  if (!GST_CLOCK_TIME_IS_VALID(time)) {
    return;
  }
  auto position = static_cast<gint64>(time);
  {
    std::lock_guard lock(restart_mutex_);
    if (next_seek_ >= 0) {
      return;  // brings a new frame
    }
    restart_position_ = position;
  }
  while (true) {
    // At the speed play() would set, which then need not seek again.
    const double pending = pending_rate_.load();
    const double rate = pending > 0 ? pending : 1.0;
    if (gst_element_seek(playbin_, rate, GST_FORMAT_TIME,
                         static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH |
                                                   GST_SEEK_FLAG_ACCURATE),
                         GST_SEEK_TYPE_SET, position, GST_SEEK_TYPE_NONE,
                         static_cast<gint64>(GST_CLOCK_TIME_NONE))) {
      rate_.store(rate);
    } else {
      ihs::log::warn("[VideoPlayer] Cannot redraw the paused picture");
    }
    // Changes made meanwhile, as by a slider, then take one more redraw.
    gst_element_get_state(playbin_, nullptr, nullptr, 2 * GST_SECOND);
    std::lock_guard lock(restart_mutex_);
    if (restart_position_ == position) {
      restart_position_ = -1;
      return;
    }
    position = restart_position_;  // SeekTo was called
  }
}

void VideoPlayer::ScheduleSettings() {
  // settings_mutex_ is held.
  if (settings_source_) {
    return;
  }
  settings_source_ = g_idle_source_new();
  g_source_set_callback(settings_source_, OnSettings, this, nullptr);
  g_source_attach(settings_source_, context_);
}

void VideoPlayer::ScheduleSettingsRetry() {
  std::lock_guard lock(settings_mutex_);
  if (settings_source_) {
    return;  // a newer change is on its way already
  }
  settings_source_ = g_timeout_source_new(kSettingsRetryMs);
  g_source_set_callback(settings_source_, OnSettings, this, nullptr);
  g_source_attach(settings_source_, context_);
}

gboolean VideoPlayer::OnSettings(gpointer user_data) {
  auto* self = static_cast<VideoPlayer*>(user_data);
  AudioSettings audio;
  std::optional<VideoBalance> balance;
  {
    std::lock_guard lock(self->settings_mutex_);
    g_source_unref(self->settings_source_);
    self->settings_source_ = nullptr;
    audio = self->audio_settings_;
    balance = self->video_balance_;
  }
  if (!self->m_valid) {
    return G_SOURCE_REMOVE;
  }
  const bool audio_changed =
      self->audio_bin_ && (audio.channels != self->audio_applied_.channels ||
                           audio.preset != self->audio_applied_.preset ||
                           audio.mix != self->audio_applied_.mix ||
                           (!audio.equalizer.empty() && !self->equalizer_));
  const bool balance_changed = !(balance == self->balance_applied_);
  if (balance_changed) {
    self->SetBalance(*balance);
    self->balance_applied_ = balance;
    self->redraw_due_ = true;
  }
  // A playing video shows the settings with its next frame.
  if (self->target_state_ == GST_STATE_PLAYING) {
    self->redraw_due_ = false;
  }
  // A restart and a redraw wait for the pipeline, on the platform thread.
  // With a state change or a seek still in progress, as when the data it
  // needs has not arrived, that wait is as long as the network takes.  They
  // are put off until the pipeline has settled, when the waits are short.
  if ((audio_changed || self->redraw_due_) &&
      gst_element_get_state(self->playbin_, nullptr, nullptr, 0) ==
          GST_STATE_CHANGE_ASYNC) {
    self->ScheduleSettingsRetry();
    return G_SOURCE_REMOVE;
  }
  if (audio_changed) {
    self->Restart([&] { self->ApplyAudioSettings(audio); });
  }
  if (self->redraw_due_) {
    self->redraw_due_ = false;
    self->Redraw();
  }
  if (self->equalizer_ && !audio.equalizer.empty()) {
    self->SetEqualizerBands(audio.equalizer);
  }
  return G_SOURCE_REMOVE;
}

void VideoPlayer::StartAudioStallCheck() {
  if (audio_stall_source_ || !audio_upgraded_) {
    return;
  }
  if (audio_sink::IsSoundServer(audio_sink_name_)) {
    audio_stall_position_ = -1;
    audio_stall_source_ = g_timeout_source_new_seconds(1);
    g_source_set_callback(audio_stall_source_, OnAudioStallCheck, this,
                          nullptr);
  } else if (!audio_keeps_time_) {
    audio_ahead_count_ = 0;
    audio_stall_source_ = g_timeout_source_new(250);
    g_source_set_callback(audio_stall_source_, OnAudioPaceCheck, this, nullptr);
  } else {
    return;
  }
  g_source_attach(audio_stall_source_, context_);
}

void VideoPlayer::StopAudioStallCheck() {
  if (audio_stall_source_) {
    g_source_destroy(audio_stall_source_);
    g_source_unref(audio_stall_source_);
    audio_stall_source_ = nullptr;
  }
}

gboolean VideoPlayer::OnAudioStallCheck(gpointer user_data) {
  auto* self = static_cast<VideoPlayer*>(user_data);
  gint64 position = -1;
  GstState state = GST_STATE_NULL;
  gst_element_get_state(self->playbin_, &state, nullptr, 0);
  if (!self->m_valid || !self->audio_upgraded_ || state != GST_STATE_PLAYING ||
      self->target_state_ != GST_STATE_PLAYING ||
      !gst_element_query_position(self->playbin_, GST_FORMAT_TIME, &position)) {
    self->StopAudioStallCheck();  // started again on PLAYING
    return G_SOURCE_REMOVE;
  }
  const bool moved = position != self->audio_stall_position_;
  self->audio_stall_position_ = position;
  if (moved) {
    self->audio_errors_ = 0;
  }
  if (!moved) {
    audio_sink::ForgetOutputs();
  }
  // A stall may also be the network; only a server with no output counts.
  if (moved || !audio_sink::Pick({self->audio_sink_name_}, nullptr).empty()) {
    return G_SOURCE_CONTINUE;
  }
  ihs::log::warn("[VideoPlayer] Audio output gone; playing without sound");
  self->GoSilent();
  return G_SOURCE_REMOVE;
}

gboolean VideoPlayer::OnAudioPaceCheck(gpointer user_data) {
  // More than a device buffers.
  constexpr gint64 kFarAhead = GST_SECOND;
  constexpr gint64 kLongEnough = 3 * GST_SECOND;
  auto* self = static_cast<VideoPlayer*>(user_data);
  GstClock* clock = gst_element_get_clock(self->playbin_);
  if (!self->m_valid || !self->audio_upgraded_ || !clock) {
    gst_clear_object(&clock);
    self->StopAudioStallCheck();  // started again on PLAYING
    return G_SOURCE_REMOVE;
  }
  GstState state = GST_STATE_NULL;
  gst_element_get_state(self->playbin_, &state, nullptr, 0);
  const auto now = static_cast<gint64>(
      state == GST_STATE_PLAYING ? gst_clock_get_time(clock) -
                                       gst_element_get_base_time(self->playbin_)
                                 : gst_element_get_start_time(self->playbin_));
  gst_object_unref(clock);
  if (self->audio_end_ > now + kFarAhead) {
    // Twice, as a loop or seek sets the two back at different moments.
    if (++self->audio_ahead_count_ < 2) {
      return G_SOURCE_CONTINUE;
    }
    ihs::log::warn("[VideoPlayer] {} plays to nothing; playing without sound",
                   self->audio_sink_name_);
    audio_sink::NoteLocalUnusable(true);
    self->GoSilent();
    return G_SOURCE_REMOVE;
  }
  self->audio_ahead_count_ = 0;
  if (now > kLongEnough && state == GST_STATE_PLAYING) {
    self->audio_keeps_time_ = true;
    self->StopAudioStallCheck();
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

void VideoPlayer::GoSilent() {
  StopAudioStallCheck();
  GstElement* silent = MakeSilentSink();
  if (!silent) {
    return;
  }
  // They go with the bin.
  audio_bin_ = audio_convert_ = audio_resample_ = nullptr;
  audio_scaletempo_ = audio_capsfilter_ = nullptr;
  equalizer_ = nullptr;
  audio_upgraded_ = false;
  Restart([&] {
    // NULL drops what else failed because the sink did.  A failed start leaves
    // playbin without a source to play, until it is given one.
    gst_element_set_state(playbin_, GST_STATE_NULL);
    gst_element_set_state(playbin_, GST_STATE_READY);
    g_object_set(playbin_, "uri", uri_.c_str(), nullptr);
    g_object_set(playbin_, "audio-sink", silent, nullptr);
  });
}

GstPadProbeReturn VideoPlayer::OnSinkAudio(GstPad* pad,
                                           GstPadProbeInfo* info,
                                           gpointer user_data) {
  auto* self = static_cast<VideoPlayer*>(user_data);
  if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER) {
    const GstBuffer* buffer = GST_PAD_PROBE_INFO_BUFFER(info);
    GstEvent* event = gst_pad_get_sticky_event(pad, GST_EVENT_SEGMENT, 0);
    if (!event) {
      return GST_PAD_PROBE_OK;
    }
    if (GST_BUFFER_PTS_IS_VALID(buffer)) {
      const GstSegment* segment = nullptr;
      gst_event_parse_segment(event, &segment);
      const guint64 end = gst_segment_to_running_time(segment, GST_FORMAT_TIME,
                                                      GST_BUFFER_PTS(buffer));
      if (GST_CLOCK_TIME_IS_VALID(end)) {
        self->audio_end_ = static_cast<gint64>(end);
      }
    }
    gst_event_unref(event);
    return GST_PAD_PROBE_OK;
  }
  const GstEventType type = GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info));
  if (type == GST_EVENT_FLUSH_STOP || type == GST_EVENT_STREAM_START) {
    self->audio_end_ = 0;  // running time starts over
  }
  return GST_PAD_PROBE_OK;
}

void VideoPlayer::OnPlaybackEnded() {
  if (is_looping_) {
    IHS_DEBUG("[VideoPlayer] Looping: restarting pipeline");
    is_buffering_ = false;
    // The READY round-trip resets the pipeline's segment rate to 1.0.
    // Invalidate our cached rate so the next ApplyPlaybackSpeed call
    // (fired from OnMediaStateChange on PLAYING) re-sends the user's
    // chosen pending_rate_.
    rate_.store(-2.0);
    gst_element_set_state(playbin_, GST_STATE_READY);
    gst_element_set_state(playbin_, GST_STATE_PLAYING);
    return;
  }
  const auto sink = CurrentEventSink();
  if (sink) {
    IHS_DEBUG("[VideoPlayer] OnPlaybackEnded");
    auto res = flutter::EncodableMap({{flutter::EncodableValue("event"),
                                       flutter::EncodableValue("completed")}});
    sink->Success(flutter::EncodableValue(
        std::in_place_type<flutter::EncodableMap>, std::move(res)));
  }
}

void VideoPlayer::OnMediaInitialized() {}

void VideoPlayer::OnMediaStateChange(const GstState state) {
  if (state == GST_STATE_NULL) {
    SetBuffering(true);
    SendBufferingUpdate();
  } else {
    SetBuffering(false);

    if (state == GST_STATE_PLAYING) {
      IHS_DEBUG("[VideoPlayer] message state changed, start playing {}",
                m_texture_id);
      if (has_video_) {
        prepare(this);
      }
      is_initialized_ = true;
      ApplyPlaybackSpeed();
      // Forward seeded discoverer metadata + album art on each PLAYING
      // transition. Idempotent on the Dart side.
      SendMediaInfo();

      // Without an audio sink, look again: a sound server may be up by now, or
      // a device plugged in later.
      if (!audio_upgraded_) {
        StartAudioMonitor();
        ScheduleAudioUpgrade();
      }
      StartAudioStallCheck();
    } else if (state == GST_STATE_PAUSED) {
      if (!is_initialized_) {
        OnPrerolled();
      }
    } else if (state == GST_STATE_READY) {
      IHS_DEBUG("[VideoPlayer] message state changed, ready {}", m_texture_id);
    }
  }
}

void VideoPlayer::OnMediaError(GstMessage* msg) {
  GError* err;
  gchar* debug_info;
  gst_message_parse_error(msg, &err, &debug_info);
  const std::string error_msg = err->message ? err->message : "Unknown error";
  ihs::log::error("[VideoPlayer] Error: {}:{}", GST_OBJECT_NAME(msg->src),
                  error_msg);
  if (debug_info) {
    ihs::log::error("[VideoPlayer] {}", debug_info);
    g_free(debug_info);
  }
  g_clear_error(&err);

  // The clip can go on without its sound.  Not over and over, though.
  if (audio_bin_ &&
      gst_object_has_as_ancestor(msg->src, GST_OBJECT(audio_bin_)) &&
      audio_errors_ < 3) {
    ++audio_errors_;
    ihs::log::warn("[VideoPlayer] {} failed; playing without sound",
                   audio_sink_name_);
    if (!audio_sink::IsSoundServer(audio_sink_name_)) {
      audio_sink::NoteLocalUnusable(true);
    }
    GoSilent();
    return;
  }

  ReportError(error_msg);
}

void VideoPlayer::OnMediaDurationChange() {
  GstQuery* query = gst_query_new_duration(GST_FORMAT_TIME);
  if (gst_element_query(playbin_, query)) {
    gst_query_parse_duration(query, nullptr, &duration_);
  }
  gst_query_unref(query);
}

void VideoPlayer::SendInitialized() {
  const auto sink = CurrentEventSink();
  if (!sink) {
    return;
  }
  auto event = flutter::EncodableMap(
      {{flutter::EncodableValue("event"),
        flutter::EncodableValue("initialized")},
       {flutter::EncodableValue("duration"),
        flutter::EncodableValue(
            std::in_place_type<int64_t>,
            static_cast<int64_t>(duration_ / GST_MSECOND))}});

  event.insert({flutter::EncodableValue("width"),
                flutter::EncodableValue(std::in_place_type<int32_t>,
                                        static_cast<int32_t>(width_))});
  event.insert({flutter::EncodableValue("height"),
                flutter::EncodableValue(std::in_place_type<int32_t>,
                                        static_cast<int32_t>(height_))});
  event.insert({flutter::EncodableValue("isAudioOnly"),
                flutter::EncodableValue(!has_video_)});

  sink->Success(flutter::EncodableValue(
      std::in_place_type<flutter::EncodableMap>, std::move(event)));
}

void VideoPlayer::OnTag(const GstTagList* list,
                        const gchar* tag,
                        gpointer /* user_data */) {
  const std::string tag_str = tag;
  if (const auto type = gst_tag_get_type(tag);
      tag_str == "audio-codec" && type == 64) {
    gchar* value = nullptr;
    if (gst_tag_list_get_string(list, tag, &value) && value) {
      ihs::log::debug("[VideoPlayer] audio-codec: {}", value);
      g_free(value);
    }
  } else if (tag_str == "video-codec" && type == 64) {
    gchar* value = nullptr;
    if (gst_tag_list_get_string(list, tag, &value) && value) {
      ihs::log::debug("[VideoPlayer] video-codec: {}", value);
      g_free(value);
    }
  } else if (tag_str == "maximum-bitrate" && type == 28) {
    guint value = 0;
    if (gst_tag_list_get_uint(list, tag, &value)) {
      ihs::log::debug("[VideoPlayer] maximum-bitrate: {}", value);
    }
  } else if (tag_str == "minimum-bitrate" && type == 28) {
    guint value = 0;
    if (gst_tag_list_get_uint(list, tag, &value)) {
      ihs::log::debug("[VideoPlayer] minimum-bitrate: {}", value);
    }
  } else if (tag_str == "bitrate" && type == 28) {
    guint value = 0;
    if (gst_tag_list_get_uint(list, tag, &value)) {
      ihs::log::debug("[VideoPlayer] bitrate: {}", value);
    }
  }
}

// Runs on the first CAPS event into the video sink bin, before any buffer.
// v4l2convert stays in the path only when it has work to do and can do it:
// the decoder's output is not NV12 already, and the converter accepts the
// caps.  Otherwise the bin's input is pointed straight at videoconvert,
// which is the path without a converter.
bool VideoPlayer::IsFrameFormat(const GstCaps* caps) {
  if (gst_caps_get_size(caps) == 0) {
    return false;
  }
  const GstStructure* st = gst_caps_get_structure(caps, 0);
  const gchar* format = gst_structure_get_string(st, "format");
  // dma-buf caps carry the pixel format as a DRM fourcc in drm-format, with
  // an optional ":<modifier>"; NV12 is "NV12" there too.
  if (format && std::string_view(format) == "DMA_DRM") {
    format = gst_structure_get_string(st, "drm-format");
  }
  if (format == nullptr) {
    return false;
  }
  const std::string_view f(format);
  return f.substr(0, 4) == kFrameFormat && (f.size() == 4 || f[4] == ':');
}

GstPadProbeReturn VideoPlayer::OnFirstBuffer(GstPad* pad,
                                             GstPadProbeInfo* info,
                                             gpointer user_data) {
  const auto obj = static_cast<VideoPlayer*>(user_data);
  if (obj->vk_ring_) {
    return GST_PAD_PROBE_REMOVE;  // Vulkan path: nothing to report
  }
  if (!obj->dmabuf_caps_ready_.load(std::memory_order_acquire)) {
    // The pipeline prerolls before the GL setup queries the context; report
    // the first buffer after it has.
    return GST_PAD_PROBE_OK;
  }
  GstCaps* caps = gst_pad_get_current_caps(pad);
  dmabuf_probe::LogBuffer(GST_PAD_PROBE_INFO_BUFFER(info), caps,
                          obj->dmabuf_caps_);
  if (caps != nullptr) {
    gst_caps_unref(caps);
  }
  return GST_PAD_PROBE_REMOVE;
}

GstPadProbeReturn VideoPlayer::OnSinkCapsQuery(GstPad* /* pad */,
                                               GstPadProbeInfo* info,
                                               gpointer user_data) {
  GstQuery* query = GST_PAD_PROBE_INFO_QUERY(info);
  const auto obj = static_cast<VideoPlayer*>(user_data);
  if (obj->direct_.load(std::memory_order_acquire)) {
    // The bin's input is the sink, which takes anything.  Answer for
    // videoconvert instead: a stream that changes may go back to it, and a
    // decoder given the choice picks dma-buf caps videoconvert does not take.
    GstPad* vc_sink = gst_element_get_static_pad(obj->video_convert_, "sink");
    if (GST_QUERY_TYPE(query) == GST_QUERY_ACCEPT_CAPS) {
      GstCaps* caps = nullptr;
      gst_query_parse_accept_caps(query, &caps);
      gst_query_set_accept_caps_result(
          query, gst_pad_query_accept_caps(vc_sink, caps));
    } else if (GST_QUERY_TYPE(query) == GST_QUERY_CAPS) {
      GstCaps* filter = nullptr;
      gst_query_parse_caps(query, &filter);
      GstCaps* caps = gst_pad_query_caps(vc_sink, filter);
      gst_query_set_caps_result(query, caps);
      gst_caps_unref(caps);
    }
    gst_object_unref(vc_sink);
    return GST_PAD_PROBE_OK;
  }
  if (obj->hw_convert_ == nullptr) {
    return GST_PAD_PROBE_OK;  // videoconvert answers for itself
  }
  if (GST_QUERY_TYPE(query) == GST_QUERY_ACCEPT_CAPS) {
    // Accept what videoconvert takes even when v4l2convert does not: OnSinkCaps
    // routes it around v4l2convert.  That is the frame format the caps answer
    // below offers first, and any format a decoder insists on: playbin adds a
    // decoder's own formats to the answer, so a Pi 4's HEVC decoder settles on
    // its column format, which the ISP does not take, and the stream ended
    // not-negotiated.
    gboolean accepted = FALSE;
    gst_query_parse_accept_caps_result(query, &accepted);
    if (accepted) {
      return GST_PAD_PROBE_OK;
    }
    GstCaps* caps = nullptr;
    gst_query_parse_accept_caps(query, &caps);
    if (caps != nullptr) {
      GstPad* vc_sink = gst_element_get_static_pad(obj->video_convert_, "sink");
      gst_query_set_accept_caps_result(
          query, gst_pad_query_accept_caps(vc_sink, caps));
      gst_object_unref(vc_sink);
    }
    return GST_PAD_PROBE_OK;
  }
  if (GST_QUERY_TYPE(query) != GST_QUERY_CAPS) {
    return GST_PAD_PROBE_OK;
  }
  GstCaps* result = nullptr;
  gst_query_parse_caps_result(query, &result);
  // An empty answer is handled too: v4l2convert may accept nothing the
  // decoder offers.
  if (result == nullptr || gst_caps_is_any(result)) {
    return GST_PAD_PROBE_OK;
  }
  // The answer comes from v4l2convert, which may not take the frame format
  // at all (an i.MX ISI accepts no NV12) or lists it after others.  A decoder
  // takes the first format it can produce, and playsink converts to the rest
  // on the CPU: an i.MX vpudec's NV12 went to YUY2 in software and back to
  // NV12 in the ISI, at a fraction of the frame rate.  So list first what
  // videoconvert, the bypass target, accepts in the frame format; a decoder
  // that produces it then skips both conversions, and OnSinkCaps takes
  // v4l2convert out of the path.
  GstCaps* filter = nullptr;
  gst_query_parse_caps(query, &filter);
  GstPad* vc_sink = gst_element_get_static_pad(obj->video_convert_, "sink");
  GstCaps* vc_caps = gst_pad_query_caps(vc_sink, filter);
  gst_object_unref(vc_sink);
  GstCaps* want = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING,
                                      kFrameFormat, nullptr);
  GstCaps* preferred =
      gst_caps_intersect_full(vc_caps, want, GST_CAPS_INTERSECT_FIRST);
  gst_caps_unref(want);
  gst_caps_unref(vc_caps);
  if (gst_caps_is_empty(preferred)) {
    gst_caps_unref(preferred);
    return GST_PAD_PROBE_OK;
  }
  GstCaps* ordered = gst_caps_merge(preferred, gst_caps_copy(result));
  gst_query_set_caps_result(query, ordered);
  gst_caps_unref(ordered);
  return GST_PAD_PROBE_OK;
}

GstPadProbeReturn VideoPlayer::OnConvertCaps(GstPad* /* pad */,
                                             GstPadProbeInfo* info,
                                             gpointer user_data) {
  GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
  if (GST_EVENT_TYPE(event) != GST_EVENT_CAPS) {
    return GST_PAD_PROBE_OK;
  }
  GstCaps* caps = nullptr;
  gst_event_parse_caps(event, &caps);
  const auto obj = static_cast<VideoPlayer*>(user_data);
  GstCaps* yuv = dmabuf_import::YuvCaps(caps, kFrameFormat);
  g_object_set(obj->frame_filter_, "caps", yuv, nullptr);
  gst_caps_unref(yuv);
  // Drawing a frame with GL scales it, so it keeps its size.  videoscale would
  // read it with the CPU, which takes 0.4 s for a 720p frame of the i.MX 8M
  // Plus' v4l2h264dec.  The Vulkan ring takes one size only.
  int width = 0;
  int height = 0;
  const GstStructure* st = gst_caps_get_structure(caps, 0);
  if (!obj->vk_ring_ && gst_structure_get_int(st, "width", &width) &&
      gst_structure_get_int(st, "height", &height)) {
    GstCaps* size =
        gst_caps_new_simple("video/x-raw", "width", G_TYPE_INT, width, "height",
                            G_TYPE_INT, height, nullptr);
    g_object_set(obj->size_filter_, "caps", size, nullptr);
    gst_caps_unref(size);
  }
  GstVideoColorimetry color{};
  if (!dmabuf_import::FillColorimetry(caps, color)) {
    return GST_PAD_PROBE_OK;
  }
  gchar* text = gst_video_colorimetry_to_string(&color);
  caps = gst_caps_copy(caps);
  gst_caps_set_simple(caps, "colorimetry", G_TYPE_STRING, text, nullptr);
  g_free(text);
  GstEvent* replacement = gst_event_new_caps(caps);
  gst_caps_unref(caps);
  gst_event_set_seqnum(replacement, gst_event_get_seqnum(event));
  gst_event_unref(event);
  GST_PAD_PROBE_INFO_DATA(info) = replacement;
  return GST_PAD_PROBE_OK;
}

GstPadProbeReturn VideoPlayer::OnFrameCaps(GstPad* /* pad */,
                                           GstPadProbeInfo* info,
                                           gpointer user_data) {
  GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
  if (GST_EVENT_TYPE(event) != GST_EVENT_CAPS) {
    return GST_PAD_PROBE_OK;
  }
  GstCaps* caps = nullptr;
  gst_event_parse_caps(event, &caps);
  GstVideoInfo video;
  if (gst_video_info_from_caps(&video, caps)) {
    auto* obj = static_cast<VideoPlayer*>(user_data);
    std::lock_guard lock(obj->gst_mutex_);
    // What the caps leave out is filled in as for videoconvert, or a frame
    // that comes straight from the decoder loses its range.
    if (!dmabuf_import::FillColorimetry(caps, obj->frame_color_)) {
      obj->frame_color_ = GST_VIDEO_INFO_COLORIMETRY(&video);
    }
    obj->frame_width_ = static_cast<guint>(GST_VIDEO_INFO_WIDTH(&video));
    obj->frame_height_ = static_cast<guint>(GST_VIDEO_INFO_HEIGHT(&video));
    obj->stream_fps_ = GST_VIDEO_INFO_FPS_D(&video) > 0
                           ? static_cast<double>(GST_VIDEO_INFO_FPS_N(&video)) /
                                 GST_VIDEO_INFO_FPS_D(&video)
                           : 0;
  }
  return GST_PAD_PROBE_OK;
}

GstPadProbeReturn VideoPlayer::OnFrameAllocation(GstPad* pad,
                                                 GstPadProbeInfo* info,
                                                 gpointer user_data) {
  GstQuery* query = GST_PAD_PROBE_INFO_QUERY(info);
  // Once, on the way in: a probe also sees the answer.
  if ((GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_PUSH) == 0) {
    return GST_PAD_PROBE_OK;
  }
  const bool allocation = GST_QUERY_TYPE(query) == GST_QUERY_ALLOCATION;
  if (!allocation && GST_QUERY_TYPE(query) != GST_QUERY_DRAIN) {
    return GST_PAD_PROBE_OK;
  }
  // Both ask for every frame back, which a V4L2 decoder may need to change its
  // frame size.
  static_cast<VideoPlayer*>(user_data)->ReleaseFrames();
  if (!allocation) {
    return GST_PAD_PROBE_OK;  // and the sink lets go of its last one
  }
  // An allocation query answered here does not reach the sink.
  GstQuery* drain = gst_query_new_drain();
  gst_pad_query(pad, drain);
  gst_query_unref(drain);
  gst_query_add_allocation_meta(query, GST_VIDEO_META_API_TYPE, nullptr);
  return GST_PAD_PROBE_HANDLED;
}

void VideoPlayer::ReleaseFrames() {
  std::lock_guard lock(gst_mutex_);
  if (!m_valid || !dmabuf_import_) {
    return;
  }
  std::lock_guard ctx_lock(g_texture_context_mutex);
  if (m_registrar->texture_registrar()->TextureMakeCurrent()) {
    dmabuf_import_->Clear();
    m_registrar->texture_registrar()->TextureClearCurrent();
  }
}

void VideoPlayer::ReleaseHwConvert() const {
  if (hw_convert_ == nullptr) {
    return;
  }
  // Locked, or the bin would open it again with its next state change.
  gst_element_set_locked_state(hw_convert_, TRUE);
  gst_element_set_state(hw_convert_, GST_STATE_NULL);
}

void VideoPlayer::ConvertAgain(GstGhostPad* bin_sink) {
  GstPad* vc_sink = gst_element_get_static_pad(video_convert_, "sink");
  GstPad* sink_pad = gst_element_get_static_pad(sink_, "sink");
  if (GstPad* peer = gst_pad_get_peer(vc_sink)) {
    gst_pad_unlink(peer, vc_sink);  // v4l2convert, released already
    gst_object_unref(peer);
  }
  // The new target first: it lets go of the sink.
  if (gst_ghost_pad_set_target(bin_sink, vc_sink) &&
      gst_pad_link(scale_src_, sink_pad) == GST_PAD_LINK_OK) {
    ihs::log::info("[VideoPlayer] the stream changed; converting it now");
  } else {
    ihs::log::error("[VideoPlayer] Failed to convert the changed stream");
  }
  direct_.store(false, std::memory_order_release);
  sink_column_.store(false, std::memory_order_release);
  sink_i420_.store(false, std::memory_order_release);
  gst_object_unref(scale_src_);
  scale_src_ = nullptr;
  gst_object_unref(sink_pad);
  gst_object_unref(vc_sink);
}

GstPadProbeReturn VideoPlayer::OnSinkCaps(GstPad* pad,
                                          GstPadProbeInfo* info,
                                          gpointer user_data) {
  GstEvent* event = GST_PAD_PROBE_INFO_EVENT(info);
  if (GST_EVENT_TYPE(event) != GST_EVENT_CAPS) {
    return GST_PAD_PROBE_OK;
  }
  const auto obj = static_cast<VideoPlayer*>(user_data);
  GstCaps* caps = nullptr;
  gst_event_parse_caps(event, &caps);

  const GstStructure* st = gst_caps_get_structure(caps, 0);
  const gchar* format = gst_structure_get_string(st, "format");
  if (format && std::string_view(format) == "DMA_DRM") {
    format = gst_structure_get_string(st, "drm-format");
  }
  const bool already_nv12 = IsFrameFormat(caps);

  // I420 goes straight to the sink, converted by no one: the GL setup imports
  // it (YU12, or three R8 planes) or, failing that, the upload path interleaves
  // it on the CPU; the Vulkan shader takes it as it is.  A V4L2 decoder keeps
  // the format its driver picked when the stream was set whenever downstream
  // accepts it, and playbin always lets it (it adds the decoder's own formats
  // to the sink's answer), so a Pi 4's YU12 cannot be steered to NV12; this
  // spares converting every frame in the ISP.
  const bool i420 =
      format != nullptr && (std::string_view(format) == "I420" ||
                            std::string_view(format).substr(0, 4) == "YU12");
  // Column NV12, a Pi's HEVC decoder's, goes straight to the sink too: the
  // Vulkan shader takes it, and so does the GL setup when it can import it.
  // The ISP does not take it, and videoconvert turns 1080p into NV12 at about
  // half speed on a Pi 4.  Otherwise it is left to videoconvert below.
  const bool gl_column =
      obj->dmabuf_caps_ready_.load(std::memory_order_acquire) &&
      obj->dmabuf_import_ != nullptr &&
      dmabuf_import::Importer::ColumnUsable(obj->dmabuf_caps_);
  const bool column = format != nullptr &&
                      std::string_view(format) == "NV12_128C8" &&
                      (obj->vk_ring_ || gl_column);

  // Later caps, with frames going straight to the sink.  They may change size
  // in GL, where drawing them takes care of it.  Anything else new goes through
  // videoconvert and videoscale from here on.
  if (obj->scale_src_ != nullptr) {
    int width = 0;
    int height = 0;
    gst_structure_get_int(st, "width", &width);
    gst_structure_get_int(st, "height", &height);
    const bool same_size =
        width == obj->direct_width_ && height == obj->direct_height_;
    if ((obj->sink_column_ ? column : i420) && (same_size || !obj->vk_ring_)) {
      return GST_PAD_PROBE_OK;
    }
    obj->ConvertAgain(GST_GHOST_PAD(pad));
    return GST_PAD_PROBE_REMOVE;
  }

  if (i420 || column) {
    GstPad* sink_pad = gst_element_get_static_pad(obj->sink_, "sink");
    if (GstPad* peer = gst_pad_get_peer(sink_pad)) {
      gst_pad_unlink(peer, sink_pad);
      obj->scale_src_ = peer;  // linked again by ConvertAgain
    }
    gst_structure_get_int(st, "width", &obj->direct_width_);
    gst_structure_get_int(st, "height", &obj->direct_height_);
    if (gst_ghost_pad_set_target(GST_GHOST_PAD(pad), sink_pad)) {
      (column ? obj->sink_column_ : obj->sink_i420_)
          .store(true, std::memory_order_release);
      obj->direct_.store(true, std::memory_order_release);
      obj->ReleaseHwConvert();
      ihs::log::info("[VideoPlayer] converters bypassed ({} to the sink)",
                     column ? "column NV12" : "I420");
    } else {
      ihs::log::error("[VideoPlayer] Failed to bypass the converters");
    }
    gst_object_unref(sink_pad);
    return GST_PAD_PROBE_OK;  // stays, for a stream that changes
  }
  if (obj->hw_convert_ == nullptr) {
    return GST_PAD_PROBE_REMOVE;  // videoconvert is the bin's input already
  }

  // Negotiation ran against v4l2convert's sink, so the caps may only suit
  // it (dma-buf).  Bypass only to a videoconvert that accepts them too.
  GstPad* hw_sink = gst_element_get_static_pad(obj->hw_convert_, "sink");
  const bool hw_ok = gst_pad_query_accept_caps(hw_sink, caps);
  gst_object_unref(hw_sink);
  GstPad* vc_sink = gst_element_get_static_pad(obj->video_convert_, "sink");
  const bool vc_ok = gst_pad_query_accept_caps(vc_sink, caps);

  if (hw_ok && !(already_nv12 && vc_ok)) {
    gst_object_unref(vc_sink);
    ihs::log::info("[VideoPlayer] v4l2convert converts {} to {}",
                   format ? format : "?", kFrameFormat);
    return GST_PAD_PROBE_REMOVE;
  }
  if (!vc_ok) {
    gst_object_unref(vc_sink);
    ihs::log::warn("[VideoPlayer] neither converter accepts {}",
                   format ? format : "?");
    return GST_PAD_PROBE_REMOVE;
  }

  // gst_element_link_filtered put a capsfilter between the two converters,
  // so unlink videoconvert from whatever feeds it, not from v4l2convert.
  if (GstPad* peer = gst_pad_get_peer(vc_sink)) {
    gst_pad_unlink(peer, vc_sink);
    gst_object_unref(peer);
  }
  if (gst_ghost_pad_set_target(GST_GHOST_PAD(pad), vc_sink)) {
    obj->ReleaseHwConvert();
  } else {
    ihs::log::error("[VideoPlayer] Failed to bypass v4l2convert");
  }
  gst_object_unref(vc_sink);
  ihs::log::info("[VideoPlayer] v4l2convert bypassed ({})",
                 already_nv12 ? "input is already the target format"
                              : "caps not accepted");
  return GST_PAD_PROBE_REMOVE;
}

void VideoPlayer::handoff_handler(GstElement* /* fakesink */,
                                  GstBuffer* buffer,
                                  GstPad* /* pad */,
                                  void* user_data) {
  const auto obj = static_cast<VideoPlayer*>(user_data);
  if (!obj->m_valid || !obj->is_initialized_ || !obj->has_video_ ||
      obj->skip_frames_) {
    return;
  }
  DrawFrame(obj, buffer);
}

void VideoPlayer::FitTarget() {
  if (convert_id_ == 0) {
    return;
  }
  for (const GLuint name : gl_lease_->TakeUnused()) {
    glDeleteTextures(1, &name);
  }
  // A paused video draws only when it is told to; it keeps its size and does
  // not count.
  if (resize_failed_ || target_state_ != GST_STATE_PLAYING) {
    return;
  }
  // Played faster, more frames a second are drawn.
  const double rate = rate_;
  ConvertGroup* const group = GetConvertGroup();
  const FrameSize size = group->OnFrame(
      convert_id_, rate > 0 ? stream_fps_ * rate : stream_fps_, NowMs());
  const auto w = static_cast<GLsizei>(size.width);
  const auto h = static_cast<GLsizei>(size.height);
  if (w == shader_->target_width && h == shader_->target_height) {
    return;
  }
  const GLuint replaced = shader_->resize_target(w, h);
  if (replaced == 0) {
    resize_failed_ = true;
    ihs::log::warn("[VideoPlayer] cannot convert at {}x{}; staying at {}x{}", w,
                   h, shader_->target_width, shader_->target_height);
    return;
  }
  // Never drawn, so the engine never had it: a size that changed again before
  // the first frame at it was done.
  if (replaced != gl_texture_name_) {
    glDeleteTextures(1, &replaced);
  }
  ihs::log::info("[VideoPlayer] converting {}x{} at {}x{}", width_, height_, w,
                 h);
}

void VideoPlayer::PublishTarget() {
  if (convert_id_ == 0) {
    return;
  }
  gl_texture_name_ = shader_->textureId;
  gl_lease_->Publish(gl_texture_name_,
                     {static_cast<uint32_t>(shader_->target_width),
                      static_cast<uint32_t>(shader_->target_height)});
}

void VideoPlayer::DrawFrame(VideoPlayer* obj, GstBuffer* buffer) {
  std::lock_guard lock(obj->gst_mutex_);
  // Checked again under the lock Dispose releases the shader and the ring
  // under: a frame that got past the first check as Dispose began must not
  // use them.
  if (!obj->m_valid || obj->info_.finfo == nullptr) {
    return;
  }
  // The frame as it arrives: NV12, or what OnSinkCaps routed straight to the
  // sink.  In GL it has its own size, which a stream may change.
  GstVideoInfo info = obj->info_;
  const bool column = obj->sink_column_.load(std::memory_order_acquire);
  const bool direct_i420 = obj->sink_i420_.load(std::memory_order_acquire);
  const bool sized =
      !obj->vk_ring_ && obj->frame_width_ != 0 && obj->frame_height_ != 0;
  if (column || direct_i420 || sized) {
    gst_video_info_set_format(
        &info,
        column ? gst_video_format_from_string("NV12_128C8")
               : (direct_i420 ? GST_VIDEO_FORMAT_I420 : GST_VIDEO_FORMAT_NV12),
        sized ? obj->frame_width_
              : static_cast<guint>(GST_VIDEO_INFO_WIDTH(&obj->info_)),
        sized ? obj->frame_height_
              : static_cast<guint>(GST_VIDEO_INFO_HEIGHT(&obj->info_)));
  }
  GST_VIDEO_INFO_COLORIMETRY(&info) = obj->frame_color_;
  if (obj->vk_ring_) {
    if (obj->vk_stopped_) {
      return;
    }
    // The conversion records and submits on the shell's VkDevice.  BeginWork
    // keeps the shell from destroying the device until EndWork; it refuses
    // once the shell has begun shutting down, and the registrar is freed
    // soon after, so stop touching it from then on.
    auto* registrar = obj->m_registrar->texture_registrar();
    if (!registrar->TextureBeginWork()) {
      obj->vk_stopped_ = true;
      return;
    }
    // Not drawn: every image is still in use (the frame is dropped), or the
    // conversion failed.
    if (obj->vk_ring_->Draw(buffer, info, obj->DrawBalance())) {
      registrar->MarkTextureFrameAvailable(obj->m_texture_id);
    }
    registrar->TextureEndWork();
    return;
  }
  if (!obj->shader_) {
    return;
  }
  const bool i420 = GST_VIDEO_INFO_FORMAT(&info) == GST_VIDEO_FORMAT_I420;
  // The padding is known for the size the stream began with.
  const bool first_size =
      GST_VIDEO_INFO_WIDTH(&info) == obj->width_ + obj->pad_right_ &&
      GST_VIDEO_INFO_HEIGHT(&info) == obj->height_ + obj->pad_bottom_;
  const int pad_right = first_size ? obj->pad_right_ : 0;
  const int pad_bottom = first_size ? obj->pad_bottom_ : 0;
  // Zero copy where the context allows it: sample the decoder's dma-buf in
  // place.  A frame that cannot be imported takes the upload path below.
  if (obj->dmabuf_import_) {
    bool drawn = false;
    {
      std::lock_guard ctx_lock(g_texture_context_mutex);
      if (!obj->m_registrar->texture_registrar()->TextureMakeCurrent()) {
        return;  // no context (the shell is shutting down): drop the frame
      }
      obj->FitTarget();
      obj->shader_->bind_vertex_array();
      obj->dmabuf_import_->SetPadding(pad_right, pad_bottom);
      const dmabuf_import::Frame frame =
          obj->dmabuf_import_->Import(buffer, info);
      const GLuint tex = frame.tex[0];
      bool ok = false;
      if (tex != 0) {
        if (obj->dmabuf_import_->mode() == dmabuf_import::Mode::kExternal) {
          std::array<float, 9> matrix{};
          std::array<float, 3> offset{};
          dmabuf_import::RgbBalance(GST_VIDEO_INFO_COLORIMETRY(&info),
                                    obj->DrawBalance(), matrix, offset);
          ok = obj->shader_->draw_external(tex, matrix.data(), offset.data());
        } else {
          std::array<float, 9> matrix{};
          std::array<float, 3> offset{};
          dmabuf_import::YuvToRgb(GST_VIDEO_INFO_COLORIMETRY(&info), matrix,
                                  offset);
          dmabuf_import::ApplyBalance(obj->DrawBalance(), matrix, offset);
          ok = i420
                   ? obj->shader_->draw_planes3(tex, frame.tex[1], frame.tex[2],
                                                matrix.data(), offset.data())
                   : obj->shader_->draw_planes(tex, frame.tex[1], matrix.data(),
                                               offset.data());
        }
      }
      if (ok) {
        if (obj->shader_->double_buffer) {
          obj->shader_->blit_to_front();
        }
        // Holds the buffer until the GPU is done reading it.
        obj->dmabuf_import_->Submitted(buffer);
        obj->PublishTarget();
        drawn = true;
      }
      obj->dmabuf_import_->Count(drawn);
      if (!drawn && !column &&
          (tex != 0 || obj->dmabuf_import_->failures() >= 10)) {
        ihs::log::warn("[VideoPlayer] dma-buf import disabled for this player");
        obj->dmabuf_import_->Clear();
        obj->dmabuf_import_.reset();
      }
      obj->m_registrar->texture_registrar()->TextureClearCurrent();
    }
    if (drawn) {
      obj->m_registrar->texture_registrar()->MarkTextureFrameAvailable(
          obj->m_texture_id);
      return;
    }
  }
  if (column) {
    // Nothing else draws this format; OnSinkCaps checked that the import can.
    if (!obj->column_warned_) {
      obj->column_warned_ = true;
      ihs::log::error(
          "[VideoPlayer] column NV12 frame not imported ({}); no picture",
          obj->dmabuf_import_ ? obj->dmabuf_import_->last_reason() : "off");
    }
    return;
  }
  GstVideoFrame frame;
  if (gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ)) {
    // An I420 frame that was not imported: interleave U and V into the NV12
    // the upload path takes, on the CPU.
    const guint8* uv = nullptr;
    GLsizei uv_stride = 0;
    if (i420) {
      const auto cw =
          static_cast<size_t>(GST_VIDEO_FRAME_COMP_WIDTH(&frame, 1));
      const auto ch =
          static_cast<size_t>(GST_VIDEO_FRAME_COMP_HEIGHT(&frame, 1));
      obj->uv_scratch_.resize(cw * ch * 2);
      const auto* u =
          static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 1));
      const auto* v =
          static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 2));
      const auto us =
          static_cast<size_t>(GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 1));
      const auto vs =
          static_cast<size_t>(GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 2));
      for (size_t y = 0; y < ch; ++y) {
        guint8* out = obj->uv_scratch_.data() + y * cw * 2;
        for (size_t x = 0; x < cw; ++x) {
          out[2 * x] = u[y * us + x];
          out[2 * x + 1] = v[y * vs + x];
        }
      }
      uv = obj->uv_scratch_.data();
      uv_stride = static_cast<GLsizei>(cw * 2);
    }
    {
      std::lock_guard ctx_lock(g_texture_context_mutex);
      if (!obj->m_registrar->texture_registrar()->TextureMakeCurrent()) {
        // No context (the shell is shutting down): drop the frame.
        gst_video_frame_unmap(&frame);
        return;
      }
      obj->FitTarget();
      obj->shader_->bind_vertex_array();
      obj->shader_->resize_source(GST_VIDEO_INFO_WIDTH(&info) - pad_right,
                                  GST_VIDEO_INFO_HEIGHT(&info) - pad_bottom);

      if (i420) {
        obj->shader_->load_pixels(
            GST_VIDEO_FRAME_PLANE_DATA(&frame, 0), const_cast<guint8*>(uv), 1,
            GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0), 2, uv_stride);
      } else if (const guint n_planes = GST_VIDEO_INFO_N_PLANES(&info);
                 n_planes == 2) {
        // Assume NV12
        obj->shader_->load_pixels(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0),
                                  GST_VIDEO_FRAME_PLANE_DATA(&frame, 1),
                                  GST_VIDEO_FRAME_COMP_PSTRIDE(&frame, 0),
                                  GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0),
                                  GST_VIDEO_FRAME_COMP_PSTRIDE(&frame, 1),
                                  GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 1));
      } else {
        // Assume RGB
        obj->shader_->load_rgb_pixels(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0));
      }
      gst_video_frame_unmap(&frame);

      // Render NV12→RGBA into the render target
      glBindFramebuffer(GL_FRAMEBUFFER, obj->shader_->render_target());
      std::array<float, 9> matrix{};
      std::array<float, 3> offset{};
      dmabuf_import::YuvToRgb(GST_VIDEO_INFO_COLORIMETRY(&info), matrix,
                              offset);
      dmabuf_import::ApplyBalance(obj->DrawBalance(), matrix, offset);
      obj->shader_->draw_core(matrix.data(), offset.data());

      // When double-buffered, blit back→front to avoid tearing
      if (obj->shader_->double_buffer) {
        obj->shader_->blit_to_front();
      }
      obj->PublishTarget();

      obj->m_registrar->texture_registrar()->TextureClearCurrent();
    }

    obj->m_registrar->texture_registrar()->MarkTextureFrameAvailable(
        obj->m_texture_id);
    IHS_TRACE("[VideoPlayer] frame");
  } else {
    ihs::log::error("[VideoPlayer] Cannot read video frame out from buffer");
  }
}

gboolean VideoPlayer::OnBusMessage(GstBus* /* bus */,
                                   GstMessage* msg,
                                   void* user_data) {
  auto obj = static_cast<VideoPlayer*>(user_data);
  if (!obj->m_valid) {
    // Disposed: the pipeline is on its way out, and nothing more is reported.
    return TRUE;
  }
  switch (GST_MESSAGE_TYPE(msg)) {
    case GST_MESSAGE_ERROR:
      obj->OnMediaError(msg);
      return FALSE;
    case GST_MESSAGE_EOS:
    case GST_MESSAGE_SEGMENT_DONE: {
      IHS_DEBUG(
          "[VideoPlayer] {}: texture_id: {}",
          (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_EOS ? "EOS" : "Segment done"),
          obj->m_texture_id);
      obj->OnPlaybackEnded();
      break;
    }
    case GST_MESSAGE_STATE_CHANGED: {
      GstState old_state, new_state, pending_state;
      gst_message_parse_state_changed(msg, &old_state, &new_state,
                                      &pending_state);
      if (GST_MESSAGE_SRC(msg) == GST_OBJECT(obj->playbin_)) {
        obj->OnMediaStateChange(new_state);
      }
      break;
    }
    case GST_MESSAGE_DURATION_CHANGED: {
      obj->OnMediaDurationChange();
      break;
    }
#if 0
    case GST_MESSAGE_LATENCY: {
      auto src = GST_MESSAGE_SRC(msg);
      IHS_DEBUG("[VideoPlayer] Latency: {}", src->name);
      GstQuery* query;
      gboolean res;
      query = gst_query_new_latency();
      res = gst_element_query(obj->playbin_, query);
      if (res) {
        GstClockTime min_latency;
        GstClockTime max_latency;
        gst_query_parse_latency(query, &obj->is_live_, &min_latency,
                                &max_latency);
      }
      gst_query_unref(query);
      break;
    }
#endif
    case GST_MESSAGE_WARNING: {
      GError* warn_err = nullptr;
      gchar* warn_debug = nullptr;
      gst_message_parse_warning(msg, &warn_err, &warn_debug);
      ihs::log::warn(
          "[VideoPlayer] Warning: {}:{} debug={}", GST_OBJECT_NAME(msg->src),
          warn_err ? warn_err->message : "", warn_debug ? warn_debug : "");
      g_clear_error(&warn_err);
      g_free(warn_debug);
      break;
    }
    case GST_MESSAGE_ASYNC_DONE: {
      IHS_DEBUG("[VideoPlayer] Async Done");
      // bufferingEnd
      obj->OnAsyncDone();
      break;
    }
    case GST_MESSAGE_NEW_CLOCK: {
      GstClock* clock;
      gst_message_parse_new_clock(msg, &clock);
      const GstClockTime time = gst_clock_get_time(clock);
      (void)time;
      IHS_DEBUG("[VideoPlayer] New Clock: {}", time);
      break;
    }
    case GST_MESSAGE_BUFFERING: {
      // no state management needed for live pipelines
      if (obj->is_live_)
        break;

      gint percent;
      gst_message_parse_buffering(msg, &percent);
      IHS_DEBUG("[VideoPlayer] Buffering: {}% texture_id: {}", percent,
                obj->m_texture_id);

      obj->SendBufferingUpdate();

      if (percent == 100) {
        // a 100% message means buffering is done
        if (obj->is_buffering_) {
          obj->is_buffering_ = false;
          obj->SetBuffering(false);
        }
        // if the desired state is playing, resume
        if (obj->target_state_ == GST_STATE_PLAYING) {
          gst_element_set_state(obj->playbin_, GST_STATE_PLAYING);
        }
      } else {
        // buffering busy
        if (!obj->is_buffering_) {
          obj->is_buffering_ = true;
          obj->SetBuffering(true);
        }
        // Pause the pipeline while buffering.  On every message: buffering may
        // have begun before Play, or Play may have just missed the flag.
        if (obj->target_state_ == GST_STATE_PLAYING) {
          gst_element_set_state(obj->playbin_, GST_STATE_PAUSED);
        }
      }
      break;
    }
#if GSTREAMER_DEBUG
    case GST_MESSAGE_STREAM_STATUS: {
      GstStreamStatusType type;
      GstElement* owner;
      const GValue* val;
      gchar* path;
      GstTask* task = nullptr;

      IHS_DEBUG("STREAM_STATUS:");
      gst_message_parse_stream_status(msg, &type, &owner);

      val = gst_message_get_stream_status_object(msg);

      IHS_DEBUG("\ttype:   {}", static_cast<guint>(type));
      path = gst_object_get_path_string(GST_MESSAGE_SRC(msg));
      IHS_DEBUG("\tsource: {}", path);
      g_free(path);
      path = gst_object_get_path_string(GST_OBJECT(owner));
      IHS_DEBUG("\towner:  {}", path);
      g_free(path);
      IHS_DEBUG("\tobject: type {}, value {}", G_VALUE_TYPE_NAME(val),
                g_value_get_object(val));

      /* see if we know how to deal with this object */
      if (G_VALUE_TYPE(val) == GST_TYPE_TASK) {
        task = GST_TASK(g_value_get_object(val));
      }

      switch (type) {
        case GST_STREAM_STATUS_TYPE_CREATE:
          IHS_DEBUG("Created task: {}", fmt::ptr(task));
          break;
        case GST_STREAM_STATUS_TYPE_ENTER:
          IHS_DEBUG("raising task priority");
          // setpriority (PRIO_PROCESS, 0, -10);
          break;
        case GST_STREAM_STATUS_TYPE_LEAVE:
        default:
          break;
      }
      break;
    }
    case GST_MESSAGE_RESET_TIME: {
      GstClockTime running_time;
      gst_message_parse_reset_time(msg, &running_time);
      if (running_time > 0) {
        g_print("reset-time: %" GST_TIME_FORMAT, GST_TIME_ARGS(running_time));
      }
      break;
    }
    // element specific message
    case GST_MESSAGE_ELEMENT: {
      IHS_DEBUG("message-element: {}",
                gst_structure_get_name(gst_message_get_structure(msg)));
      break;
    }
#endif
    case GST_MESSAGE_TAG: {
      GstTagList* tags = nullptr;
      gst_message_parse_tag(msg, &tags);
      if (tags) {
        // Embedded album art (front cover preferred, then preview).
        GstSample* image_sample = nullptr;
        if (gst_tag_list_get_sample(tags, GST_TAG_IMAGE, &image_sample) ||
            gst_tag_list_get_sample(tags, GST_TAG_PREVIEW_IMAGE,
                                    &image_sample)) {
          obj->HandleAlbumArt(image_sample);
          gst_sample_unref(image_sample);
        }

        // Update text metadata if present and re-emit.
        bool changed = false;
        gchar* val = nullptr;
        if (gst_tag_list_get_string(tags, GST_TAG_TITLE, &val) && val) {
          obj->title_ = val;
          g_free(val);
          val = nullptr;
          changed = true;
        }
        if (gst_tag_list_get_string(tags, GST_TAG_ARTIST, &val) && val) {
          obj->artist_ = val;
          g_free(val);
          val = nullptr;
          changed = true;
        }
        if (gst_tag_list_get_string(tags, GST_TAG_ALBUM, &val) && val) {
          obj->album_ = val;
          g_free(val);
          val = nullptr;
          changed = true;
        }
        if (gst_tag_list_get_string(tags, GST_TAG_ALBUM_ARTIST, &val) && val) {
          obj->album_artist_ = val;
          g_free(val);
          val = nullptr;
          changed = true;
        }
        if (gst_tag_list_get_string(tags, GST_TAG_GENRE, &val) && val) {
          obj->genre_ = val;
          g_free(val);
          val = nullptr;
          changed = true;
        }
        if (gst_tag_list_get_string(tags, GST_TAG_AUDIO_CODEC, &val) && val) {
          obj->audio_codec_ = val;
          g_free(val);
          val = nullptr;
          changed = true;
        }
        guint track_num = 0;
        if (gst_tag_list_get_uint(tags, GST_TAG_TRACK_NUMBER, &track_num)) {
          obj->track_number_ = static_cast<int>(track_num);
          changed = true;
        }
        if (changed) {
          obj->SendMediaMetadata();
        }
        gst_tag_list_unref(tags);
      }
      break;
    }
    default:
#if GSTREAMER_DEBUG
    {
      IHS_DEBUG("GST Message Type: {}",
                gst_message_type_get_name(GST_MESSAGE_TYPE(msg)));
      break;
    }
#else
        ;
#endif
  }
  return TRUE;
}

void VideoPlayer::prepare(VideoPlayer* user_data) {
  IHS_DEBUG("[VideoPlayer] prepare");
  g_object_get(user_data->playbin_, "n-video", &user_data->n_video_, nullptr);
  IHS_DEBUG("[VideoPlayer] {} video streams", user_data->n_video_);
  g_object_get(user_data->playbin_, "current-video", &user_data->current_video_,
               nullptr);
  GstPad* pad = nullptr;
  g_signal_emit_by_name(user_data->playbin_, "get-video-pad",
                        user_data->current_video_, &pad);
  if (!pad) {
    ihs::log::error(
        "[VideoPlayer] Failed to get video pad, stream number might not exist");
    // TODO g_main_loop_quit(obj->main_loop_);
    return;
  }
  GstCaps* caps = gst_pad_get_current_caps(pad);
  gst_object_unref(pad);
  if (!caps) {
    ihs::log::error("[VideoPlayer] Failed to get caps from video pad");
    return;
  }
  std::lock_guard lock(user_data->gst_mutex_);
  if (!gst_video_info_from_caps(&user_data->info_, caps)) {
    ihs::log::error("[VideoPlayer] Fail to get video info from the cap");
  }
  gst_caps_unref(caps);
  IHS_DEBUG("[VideoPlayer] original video width: {}, height: {}",
            user_data->info_.width, user_data->info_.height);
  // Set to what the sink bin delivers.
  if (!gst_video_info_set_format(
          &user_data->info_, GST_VIDEO_FORMAT_NV12,
          static_cast<guint>(user_data->width_ + user_data->pad_right_),
          static_cast<guint>(user_data->height_ + user_data->pad_bottom_))) {
    ihs::log::error("[VideoPlayer] Failed to set the video info to target {}",
                    kFrameFormat);
  }
}

// ────────────────────────────────────────────────────────────────────────────
// Phase 1 — Foundation: audio sink bin, audio control, source-setup, album art
// ────────────────────────────────────────────────────────────────────────────

GstElement* VideoPlayer::BuildAudioSinkBin() {
  // Pick the real sink: the env-var override first, then the fallback chain.
  const char* device = std::getenv("VIDEO_PLAYER_AUDIO_DEVICE");
  const std::string picked = audio_sink::Pick(
      audio_sink::Candidates(std::getenv("VIDEO_PLAYER_AUDIO_SINK")), device);
  GstElement* real_sink =
      picked.empty() ? nullptr : audio_sink::Make(picked, device);
  if (!real_sink) {
    return nullptr;
  }
  ihs::log::info("[VideoPlayer] Selected audio sink: {}", picked);
  audio_sink_name_ = picked;
  audio_keeps_time_ = false;
  audio_end_ = 0;
  const char* provide_clock = std::getenv("VIDEO_PLAYER_AUDIO_PROVIDE_CLOCK");
  const std::string_view choice = provide_clock ? provide_clock : "";
  if (choice == "0" ||
      (choice != "1" && audio_sink::NeedsSystemClock(picked))) {
    GstClock* clock = gst_system_clock_obtain();
    gst_pipeline_use_clock(GST_PIPELINE(playbin_), clock);
    gst_object_unref(clock);
    // Not with pipewiresink's slave-method=resample: it overshoots, and the
    // pitch wavers.
  }

  audio_convert_ = gst_element_factory_make("audioconvert", "audio-convert");
  audio_resample_ = gst_element_factory_make("audioresample", "audio-resample");
  // scaletempo time-stretches audio when the segment rate isn't 1.0 so the
  // pitch stays correct. Without it, rate-change seeks make the audio drop
  // out / pitch-shift. Ships in gst-plugins-good.
  audio_scaletempo_ =
      gst_element_factory_make("scaletempo", "audio-scaletempo");
  audio_capsfilter_ = gst_element_factory_make("capsfilter", "audio-caps");
  if (!audio_convert_ || !audio_resample_ || !audio_capsfilter_) {
    ihs::log::error("[VideoPlayer] Failed to create audio sink bin elements");
    if (audio_convert_)
      gst_object_unref(audio_convert_);
    if (audio_resample_)
      gst_object_unref(audio_resample_);
    if (audio_scaletempo_)
      gst_object_unref(audio_scaletempo_);
    if (audio_capsfilter_)
      gst_object_unref(audio_capsfilter_);
    audio_convert_ = audio_resample_ = audio_capsfilter_ = nullptr;
    audio_scaletempo_ = nullptr;
    gst_object_unref(real_sink);
    return nullptr;
  }
  if (!audio_scaletempo_) {
    ihs::log::warn(
        "[VideoPlayer] scaletempo unavailable; playback rate changes will "
        "pitch-shift audio. Install gst-plugins-good.");
  }

  // Channel reordering defaults — fixes media with broken position metadata.
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(audio_convert_),
                                   "input-channels-reorder-mode")) {
    int reorder_mode = 0;
    int reorder_layout = 1;  // SMPTE
    if (const char* env = std::getenv("VIDEO_PLAYER_AUDIO_REORDER_MODE")) {
      char* end = nullptr;
      const long v = std::strtol(env, &end, 10);
      if (end != env && v >= 0 && v <= 2)
        reorder_mode = static_cast<int>(v);
    }
    if (const char* env = std::getenv("VIDEO_PLAYER_AUDIO_REORDER")) {
      char* end = nullptr;
      const long v = std::strtol(env, &end, 10);
      if (end != env && v >= 0 && v <= 4)
        reorder_layout = static_cast<int>(v);
    }
    g_object_set(audio_convert_, "input-channels-reorder-mode", reorder_mode,
                 "input-channels-reorder", reorder_layout, nullptr);
  }

  GstElement* bin = gst_bin_new("audio-sink-bin");
  gst_bin_add(GST_BIN(bin), audio_convert_);
  gst_bin_add(GST_BIN(bin), audio_resample_);
  if (audio_scaletempo_)
    gst_bin_add(GST_BIN(bin), audio_scaletempo_);
  gst_bin_add(GST_BIN(bin), audio_capsfilter_);
  gst_bin_add(GST_BIN(bin), real_sink);
  if (!audio_sink::IsSoundServer(picked)) {
    GstPad* sink_pad = gst_element_get_static_pad(real_sink, "sink");
    gst_pad_add_probe(
        sink_pad,
        static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_BUFFER |
                                     GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM |
                                     GST_PAD_PROBE_TYPE_EVENT_FLUSH),
        OnSinkAudio, this, nullptr);
    gst_object_unref(sink_pad);
  }

  // Chain: convert → resample → [scaletempo] → capsfilter → real sink
  bool linked;
  if (audio_scaletempo_) {
    linked = gst_element_link_many(audio_convert_, audio_resample_,
                                   audio_scaletempo_, audio_capsfilter_,
                                   real_sink, nullptr);
  } else {
    linked = gst_element_link_many(audio_convert_, audio_resample_,
                                   audio_capsfilter_, real_sink, nullptr);
  }
  if (!linked) {
    ihs::log::error("[VideoPlayer] Failed to link audio sink bin");
    gst_object_unref(bin);
    audio_convert_ = audio_resample_ = audio_capsfilter_ = nullptr;
    audio_scaletempo_ = nullptr;
    return nullptr;
  }

  // Add the ghost sink pad. We deliberately do NOT call
  // gst_pad_set_active() here — pad activation is the responsibility of
  // the parent's state change logic, and forcing it before the bin has a
  // parent has been observed to break uridecodebin auto-plugging on
  // audio-only sources (souphttpsrc returns GST_FLOW_NOT_LINKED).
  GstPad* pad = gst_element_get_static_pad(audio_convert_, "sink");
  GstPad* ghost = gst_ghost_pad_new("sink", pad);
  gst_element_add_pad(bin, ghost);
  gst_object_unref(pad);

  IHS_DEBUG("[VideoPlayer] Built audio sink bin (sink={})", picked);
  audio_bin_ = bin;
  AudioSettings settings;
  {
    std::lock_guard lock(settings_mutex_);
    settings = audio_settings_;
  }
  ApplyAudioSettings(settings);
  return bin;
}

void VideoPlayer::OnSourceSetup(GstElement* /*playbin*/,
                                GstElement* source,
                                gpointer /*user_data*/) {
  if (!source)
    return;
  GObjectClass* klass = G_OBJECT_GET_CLASS(source);

  // HTTP timeout (souphttpsrc): default 30s prevents indefinite hangs.
  if (g_object_class_find_property(klass, "timeout")) {
    guint timeout = 30;
    if (const char* env = std::getenv("VIDEO_PLAYER_HTTP_TIMEOUT")) {
      char* end = nullptr;
      const long val = std::strtol(env, &end, 10);
      if (end != env && val >= 0 && val < 3600) {
        timeout = static_cast<guint>(val);
      }
    }
    g_object_set(source, "timeout", timeout, nullptr);
    IHS_DEBUG("[VideoPlayer] source timeout={}s", timeout);
  }
  if (g_object_class_find_property(klass, "user-agent")) {
    if (const char* ua = std::getenv("VIDEO_PLAYER_USER_AGENT")) {
      g_object_set(source, "user-agent", ua, nullptr);
    }
  }
  if (g_object_class_find_property(klass, "proxy")) {
    if (const char* proxy = std::getenv("VIDEO_PLAYER_PROXY")) {
      g_object_set(source, "proxy", proxy, nullptr);
    }
  }
  // RTSP latency (rtspsrc) — IVI camera streams typically want low latency.
  if (g_object_class_find_property(klass, "latency")) {
    guint latency = 200;
    if (const char* env = std::getenv("VIDEO_PLAYER_RTSP_LATENCY")) {
      char* end = nullptr;
      const long val = std::strtol(env, &end, 10);
      if (end != env && val >= 0 && val < 60000) {
        latency = static_cast<guint>(val);
      }
    }
    g_object_set(source, "latency", latency, nullptr);
  }
}

void VideoPlayer::HandleAlbumArt(GstSample* sample) {
  if (!sample)
    return;
  GstBuffer* buffer = gst_sample_get_buffer(sample);
  GstCaps* caps = gst_sample_get_caps(sample);
  if (!buffer || !caps)
    return;

  const GstStructure* s = gst_caps_get_structure(caps, 0);
  const gchar* mime = s ? gst_structure_get_name(s) : "image/jpeg";

  // Filter to front cover (or undefined, which is typically the cover).
  const GstStructure* sample_info = gst_sample_get_info(sample);
  GstTagImageType image_type = GST_TAG_IMAGE_TYPE_UNDEFINED;
  if (sample_info) {
    gst_structure_get_enum(sample_info, "image-type", GST_TYPE_TAG_IMAGE_TYPE,
                           reinterpret_cast<gint*>(&image_type));
  }
  if (image_type != GST_TAG_IMAGE_TYPE_FRONT_COVER &&
      image_type != GST_TAG_IMAGE_TYPE_UNDEFINED) {
    return;
  }

  GstMapInfo map;
  if (!gst_buffer_map(buffer, &map, GST_MAP_READ))
    return;
  // 10 MB cap (see ReadMediaInfo for rationale).
  constexpr size_t kMaxAlbumArtBytes = static_cast<size_t>(10) * 1024 * 1024;
  if (map.size == 0 || map.size > kMaxAlbumArtBytes) {
    if (map.size > kMaxAlbumArtBytes) {
      ihs::log::warn(
          "[VideoPlayer] Runtime album art is {} bytes (>{} MB cap); ignoring.",
          map.size, kMaxAlbumArtBytes / (static_cast<size_t>(1024) * 1024));
    }
    gst_buffer_unmap(buffer, &map);
    return;
  }
  std::vector<uint8_t> bytes(map.data, map.data + map.size);
  gst_buffer_unmap(buffer, &map);

  SendAlbumArt(bytes, mime ? mime : "image/jpeg");
}

void VideoPlayer::SendAlbumArt(const std::vector<uint8_t>& bytes,
                               const std::string& mime) {
  const auto sink = CurrentEventSink();
  if (!sink)
    return;
  auto map = flutter::EncodableMap{
      {flutter::EncodableValue("event"), flutter::EncodableValue("albumArt")},
      {flutter::EncodableValue("mimeType"), flutter::EncodableValue(mime)},
      {flutter::EncodableValue("data"), flutter::EncodableValue(bytes)},
  };
  sink->Success(flutter::EncodableValue(
      std::in_place_type<flutter::EncodableMap>, std::move(map)));
}

void VideoPlayer::SendMediaMetadata() {
  const auto sink = CurrentEventSink();
  if (!sink)
    return;
  auto map = flutter::EncodableMap{
      {flutter::EncodableValue("event"),
       flutter::EncodableValue("mediaMetadata")},
      {flutter::EncodableValue("title"), flutter::EncodableValue(title_)},
      {flutter::EncodableValue("artist"), flutter::EncodableValue(artist_)},
      {flutter::EncodableValue("album"), flutter::EncodableValue(album_)},
      {flutter::EncodableValue("albumArtist"),
       flutter::EncodableValue(album_artist_)},
      {flutter::EncodableValue("genre"), flutter::EncodableValue(genre_)},
      {flutter::EncodableValue("trackNumber"),
       flutter::EncodableValue(track_number_)},
  };
  sink->Success(flutter::EncodableValue(
      std::in_place_type<flutter::EncodableMap>, std::move(map)));
}

void VideoPlayer::SendAudioInfo() {
  const auto sink = CurrentEventSink();
  if (!sink)
    return;
  auto map = flutter::EncodableMap{
      {flutter::EncodableValue("event"), flutter::EncodableValue("audioInfo")},
      {flutter::EncodableValue("codec"), flutter::EncodableValue(audio_codec_)},
      {flutter::EncodableValue("channels"),
       flutter::EncodableValue(audio_channels_)},
      {flutter::EncodableValue("sampleRate"),
       flutter::EncodableValue(audio_sample_rate_)},
  };
  sink->Success(flutter::EncodableValue(
      std::in_place_type<flutter::EncodableMap>, std::move(map)));
}

int VideoPlayer::GetAudioTrackCount() {
  if (!playbin_)
    return 0;
  gint n = 0;
  g_object_get(playbin_, "n-audio", &n, nullptr);
  return n;
}

void VideoPlayer::SetAudioTrack(int index) {
  if (!playbin_)
    return;
  gint n = 0;
  g_object_get(playbin_, "n-audio", &n, nullptr);
  if (index < 0 || index >= n) {
    ihs::log::warn("[VideoPlayer] SetAudioTrack({}) out of range (n={})", index,
                   n);
    return;
  }
  g_object_set(playbin_, "current-audio", index, nullptr);
}

void VideoPlayer::SetOutputChannels(int channels) {
  if (channels < 1 || channels > 8) {
    ihs::log::warn("[VideoPlayer] SetOutputChannels({}) out of range",
                   channels);
    return;
  }
  std::lock_guard lock(settings_mutex_);
  audio_settings_.channels = channels;
  // A mix to another number of channels cannot go with it.
  audio_settings_.preset.clear();
  if (static_cast<int>(audio_settings_.mix.size()) != channels) {
    audio_settings_.mix.clear();
  }
  ScheduleSettings();
}

void VideoPlayer::SetMute(bool mute) {
  if (!playbin_)
    return;
  g_object_set(playbin_, "mute", mute ? TRUE : FALSE, nullptr);
}

// ────────────────────────────────────────────────────────────────────────────
// Phase 2 — Quality & Tuning: scale, A/V offset, subtitles, channel presets
// ────────────────────────────────────────────────────────────────────────────

void VideoPlayer::SetScaleMethod(int method) {
  if (!has_video_ || !video_scale_) {
    return;
  }
  if (method < 0 || method > 9) {
    ihs::log::warn("[VideoPlayer] SetScaleMethod({}) out of range", method);
    return;
  }
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(video_scale_),
                                   "method")) {
    g_object_set(video_scale_, "method", method, nullptr);
  }
}

void VideoPlayer::SetAVOffset(int64_t offset_ms) {
  if (!playbin_)
    return;
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(playbin_), "av-offset")) {
    g_object_set(playbin_, "av-offset",
                 static_cast<gint64>(offset_ms) * GST_MSECOND, nullptr);
  }
}

void VideoPlayer::SetSubtitlesEnabled(bool enabled) {
  if (!playbin_)
    return;
  gint flags = 0;
  g_object_get(playbin_, "flags", &flags, nullptr);
  if (enabled) {
    flags |= GST_PLAY_FLAG_TEXT;
  } else {
    flags &= ~GST_PLAY_FLAG_TEXT;
  }
  g_object_set(playbin_, "flags", flags, nullptr);
}

int VideoPlayer::GetSubtitleTrackCount() {
  if (!playbin_)
    return 0;
  gint n = 0;
  g_object_get(playbin_, "n-text", &n, nullptr);
  return n;
}

void VideoPlayer::SetSubtitleTrack(int index) {
  if (!playbin_)
    return;
  gint n = 0;
  g_object_get(playbin_, "n-text", &n, nullptr);
  if (index < 0 || index >= n) {
    ihs::log::warn("[VideoPlayer] SetSubtitleTrack({}) out of range (n={})",
                   index, n);
    return;
  }
  g_object_set(playbin_, "current-text", index, nullptr);
}

void VideoPlayer::SetSubtitleUri(const std::string& uri) {
  if (!playbin_)
    return;
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(playbin_), "suburi")) {
    g_object_set(playbin_, "suburi", uri.empty() ? nullptr : uri.c_str(),
                 nullptr);
  }
}

void VideoPlayer::SetSubtitleFont(const std::string& font_desc) {
  if (!playbin_)
    return;
  if (g_object_class_find_property(G_OBJECT_GET_CLASS(playbin_),
                                   "subtitle-font-desc")) {
    g_object_set(playbin_, "subtitle-font-desc", font_desc.c_str(), nullptr);
  }
}

// Query the negotiated input channel count on audio_convert_'s sink pad.
// Returns 0 if the pad has no current caps (pipeline not yet rolling).
static int QueryInputChannels(GstElement* audio_convert) {
  if (!audio_convert)
    return 0;
  GstPad* sink = gst_element_get_static_pad(audio_convert, "sink");
  if (!sink)
    return 0;
  int channels = 0;
  if (GstCaps* caps = gst_pad_get_current_caps(sink)) {
    if (gst_caps_get_size(caps) > 0) {
      const GstStructure* s = gst_caps_get_structure(caps, 0);
      gst_structure_get_int(s, "channels", &channels);
    }
    gst_caps_unref(caps);
  }
  gst_object_unref(sink);
  return channels;
}

// The presets, for 5.1 input in SMPTE order: FL, FR, FC, LFE, RL, RR.  Two
// output rows (stereo) by six input columns.
static const std::map<std::string, AudioMix>& MixPresets() {
  static const std::map<std::string, AudioMix> presets = {
      // ITU-R BS.775 standard stereo downmix.
      {"stereo",
       {{1.0, 0.0, 0.707, 0.707, 0.707, 0.0},
        {0.0, 1.0, 0.707, 0.707, 0.0, 0.707}}},
      // Boosted dialog (FC) for the driver, modest LFE bleed.
      {"driver",
       {{1.0, 0.0, 0.85, 0.5, 0.5, 0.0}, {0.0, 1.0, 0.85, 0.5, 0.0, 0.5}}},
      // Reduced dynamic range for night listening.
      {"night",
       {{1.0, 0.0, 0.707, 0.1, 0.5, 0.0}, {0.0, 1.0, 0.707, 0.1, 0.0, 0.5}}},
      // Rear-cabin optimised — emphasise rear channels.
      {"rear",
       {{1.0, 0.0, 0.5, 0.3, 1.0, 0.0}, {0.0, 1.0, 0.5, 0.3, 0.0, 1.0}}},
  };
  return presets;
}

void VideoPlayer::SetChannelMixPreset(const std::string& preset) {
  if (preset != "surround" && MixPresets().count(preset) == 0) {
    ihs::log::warn("[VideoPlayer] Unknown channel mix preset '{}'", preset);
    return;
  }
  std::lock_guard lock(settings_mutex_);
  audio_settings_.preset = preset;
  audio_settings_.mix.clear();
  audio_settings_.channels = 0;
  ScheduleSettings();
}

void VideoPlayer::ApplyAudioSettings(const AudioSettings& settings) {
  audio_applied_ = settings;
  int channels = settings.channels;
  AudioMix mix = settings.mix;
  if (!settings.preset.empty()) {
    // The presets are for 5.1 only.  For the rest audioconvert mixes down to
    // the number of channels with its own coefficients.
    const int negotiated = QueryInputChannels(audio_convert_);
    const int input = negotiated > 0 ? negotiated : audio_channels_;
    if (settings.preset == "surround") {
      channels = input > 0 ? std::min(input, 8) : 6;
    } else {
      channels = 2;
      if (input == 6) {
        mix = MixPresets().at(settings.preset);
      } else {
        IHS_DEBUG("[VideoPlayer] Mix preset '{}' needs 6 channels, not {}",
                  settings.preset, input);
      }
    }
  }
  if (channels == 0) {
    channels = 2;
    if (const char* env = std::getenv("VIDEO_PLAYER_AUDIO_CHANNELS")) {
      char* end = nullptr;
      const long val = std::strtol(env, &end, 10);
      if (end != env && val >= 1 && val <= 8) {
        channels = static_cast<int>(val);
      }
    }
  }
  GstCaps* caps = gst_caps_new_simple("audio/x-raw", "channels", G_TYPE_INT,
                                      channels, nullptr);
  g_object_set(audio_capsfilter_, "caps", caps, nullptr);
  gst_caps_unref(caps);

  if (g_object_class_find_property(G_OBJECT_GET_CLASS(audio_convert_),
                                   "mix-matrix")) {
    // A GST_TYPE_ARRAY, by output channel, of GST_TYPE_ARRAYs of floats.
    GValue matrix = G_VALUE_INIT;
    g_value_init(&matrix, GST_TYPE_ARRAY);
    for (const std::vector<double>& row : mix) {
      GValue gst_row = G_VALUE_INIT;
      g_value_init(&gst_row, GST_TYPE_ARRAY);
      for (const double gain : row) {
        GValue cell = G_VALUE_INIT;
        g_value_init(&cell, G_TYPE_FLOAT);
        g_value_set_float(&cell, static_cast<float>(gain));
        gst_value_array_append_and_take_value(&gst_row, &cell);
      }
      gst_value_array_append_and_take_value(&matrix, &gst_row);
    }
    g_object_set_property(G_OBJECT(audio_convert_), "mix-matrix", &matrix);
    g_value_unset(&matrix);
  } else if (!mix.empty()) {
    ihs::log::warn(
        "[VideoPlayer] audioconvert mix-matrix unsupported (GStreamer < 1.20)");
  }

  if (!settings.equalizer.empty()) {
    if (!equalizer_) {
      InsertEqualizer();
    }
    if (equalizer_) {
      SetEqualizerBands(settings.equalizer);
    }
  }
}

// ────────────────────────────────────────────────────────────────────────────
// Phase 3 — Premium features: equalizer, video balance, passthrough, custom
// downmix matrix
// ────────────────────────────────────────────────────────────────────────────

void VideoPlayer::SetEqualizer(const std::vector<double>& bands) {
  if (bands.size() != 10) {
    ihs::log::warn("[VideoPlayer] SetEqualizer: expected 10 bands, got {}",
                   bands.size());
    return;
  }
  std::lock_guard lock(settings_mutex_);
  audio_settings_.equalizer = bands;
  ScheduleSettings();
}

void VideoPlayer::InsertEqualizer() {
  // Between scaletempo (or resample without it) and the capsfilter, so that it
  // works on the time-stretched audio that is heard.
  GstElement* eq = gst_element_factory_make("equalizer-10bands", "audio-eq");
  if (!eq) {
    ihs::log::warn(
        "[VideoPlayer] equalizer-10bands element unavailable; install "
        "gst-plugins-good");
    return;
  }
  GstElement* upstream =
      audio_scaletempo_ ? audio_scaletempo_ : audio_resample_;
  gst_element_unlink(upstream, audio_capsfilter_);
  gst_bin_add(GST_BIN(audio_bin_), eq);
  if (!gst_element_link_many(upstream, eq, audio_capsfilter_, nullptr)) {
    ihs::log::error("[VideoPlayer] Failed to splice equalizer into audio bin");
    gst_bin_remove(GST_BIN(audio_bin_), eq);
    gst_element_link(upstream, audio_capsfilter_);
    return;
  }
  gst_element_sync_state_with_parent(eq);
  equalizer_ = eq;
}

void VideoPlayer::SetEqualizerBands(const std::vector<double>& bands) {
  for (size_t i = 0; i < bands.size(); ++i) {
    g_object_set(equalizer_, ("band" + std::to_string(i)).c_str(),
                 std::clamp(bands[i], -24.0, 12.0), nullptr);
  }
}

void VideoPlayer::SetVideoBalance(double brightness,
                                  double contrast,
                                  double saturation,
                                  double hue) {
  if (!has_video_) {
    return;
  }
  const bool is_default =
      brightness == 0.0 && contrast == 1.0 && saturation == 1.0 && hue == 0.0;
  std::lock_guard lock(settings_mutex_);
  if (is_default && !video_balance_) {
    return;  // nothing to undo: leave the element out
  }
  video_balance_ = VideoBalance{brightness, contrast, saturation, hue};
  ScheduleSettings();
}

void VideoPlayer::SetBalance(const VideoBalance& balance) {
  // Applied where each frame is converted to RGB, on the GPU: no element in
  // the pipeline, so no copy of the frame and no restart to add one.
  const dmabuf_import::Balance next{
      static_cast<float>(std::clamp(balance.brightness, -1.0, 1.0)),
      static_cast<float>(std::clamp(balance.contrast, 0.0, 2.0)),
      static_cast<float>(std::clamp(balance.saturation, 0.0, 2.0)),
      static_cast<float>(std::clamp(balance.hue, -1.0, 1.0))};
  std::lock_guard lock(balance_mutex_);
  draw_balance_ = next;
}

dmabuf_import::Balance VideoPlayer::DrawBalance() {
  std::lock_guard lock(balance_mutex_);
  return draw_balance_;
}

void VideoPlayer::SetAudioPassthrough(bool enabled) {
  // Passthrough requires the playbin to forward encoded audio to a sink that
  // accepts encoded caps. autoaudiosink does not. The plugin can't safely
  // hot-swap the sink mid-stream, so this method updates a flag that takes
  // effect on the next media load. Document the env-var fallback as the
  // recommended deployment configuration.
  if (!playbin_)
    return;
  // The most we can do at runtime: tweak the playbin flags to permit
  // native (non-decoded) audio paths via GST_PLAY_FLAG_NATIVE_AUDIO (1<<5).
  constexpr int kNativeAudio = 1 << 5;
  gint flags = 0;
  g_object_get(playbin_, "flags", &flags, nullptr);
  if (enabled) {
    flags |= kNativeAudio;
  } else {
    flags &= ~kNativeAudio;
  }
  g_object_set(playbin_, "flags", flags, nullptr);
}

void VideoPlayer::SetChannelMixMatrix(int in_channels,
                                      int out_channels,
                                      const std::vector<double>& matrix) {
  if (in_channels <= 0 || out_channels <= 0 || in_channels > 8 ||
      out_channels > 8) {
    ihs::log::warn(
        "[VideoPlayer] SetChannelMixMatrix: invalid dimensions {}x{}",
        in_channels, out_channels);
    return;
  }
  if (static_cast<int>(matrix.size()) != in_channels * out_channels) {
    ihs::log::warn(
        "[VideoPlayer] SetChannelMixMatrix: matrix size mismatch (got {}, "
        "expected {})",
        matrix.size(), in_channels * out_channels);
    return;
  }
  AudioMix mix;
  for (auto row = matrix.begin(); row != matrix.end(); row += in_channels) {
    mix.emplace_back(row, row + in_channels);
  }
  std::lock_guard lock(settings_mutex_);
  audio_settings_.mix = std::move(mix);
  audio_settings_.channels = out_channels;
  audio_settings_.preset.clear();
  ScheduleSettings();
}

}  // namespace video_player_linux
