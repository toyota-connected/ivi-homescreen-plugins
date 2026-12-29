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

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <flutter/event_channel.h>
#include <flutter/event_stream_handler_functions.h>
#include <flutter/plugin_registrar_homescreen.h>

#include "convert_group.h"
#include "dmabuf_import.h"
#include "dmabuf_probe.h"
#include "gl/gl_context.h"
#include "gl_frame_lease.h"
#include "media_discovery.h"
#include "nv12.h"

#include <gst/gst.h>
#include <gst/video/video.h>
#include <libudev.h>

#include "messages.g.h"

class Backend;

namespace video_player_linux {

class VkFrameRing;

// Gains, by output channel and then by input channel.
using AudioMix = std::vector<std::vector<double>>;

struct AudioSettings {
  int channels{0};                // 0: the default
  std::string preset;             // sets the mix and the channels, if given
  AudioMix mix;                   // empty: audioconvert's own
  std::vector<double> equalizer;  // gain of each band, in dB
};

struct VideoBalance {
  double brightness;
  double contrast;
  double saturation;
  double hue;

  bool operator==(const VideoBalance& other) const {
    return brightness == other.brightness && contrast == other.contrast &&
           saturation == other.saturation && hue == other.hue;
  }
};

class VideoPlayer {
 public:
  VideoPlayer(flutter::PluginRegistrarDesktop* registrar,
              std::string uri,
              std::map<std::string, std::string> http_headers,
              const MediaInfo& info);
  // Releases whatever the player still holds.  Dispose() has normally done
  // this already; a player whose constructor failed has had no Dispose().
  ~VideoPlayer();

  // Takes |player| from its owner and tears it down.  The parts the platform
  // thread owns (the texture, the GL objects, the event channel) go now, on
  // the calling platform thread.  The pipeline goes on the GLib context its
  // bus watch and audio monitor run on, which then deletes the player: a bus
  // message or audio callback already running there finishes first, and none
  // runs after.  The platform thread never waits for that context, whose
  // callbacks may themselves be waiting for the platform thread.
  static void Dispose(std::unique_ptr<VideoPlayer> player);
  void SetLooping(bool isLooping);
  void SetVolume(double volume);
  void SetPlaybackSpeed(double playbackSpeed);
  void Play();
  void Pause();
  int64_t GetPosition();
  void SendBufferingUpdate();
  void SeekTo(int64_t seek);
  int64_t GetTextureId() const { return m_texture_id; };
  bool IsValid();
  bool IsAudioOnly() const { return !has_video_; }

  // Phase 1 — audio control surface
  int GetAudioTrackCount();
  void SetAudioTrack(int index);
  void SetOutputChannels(int channels);
  void SetMute(bool mute);

  // Phase 2 — quality & tuning
  void SetScaleMethod(int method);
  void SetAVOffset(int64_t offset_ms);
  void SetSubtitlesEnabled(bool enabled);
  int GetSubtitleTrackCount();
  void SetSubtitleTrack(int index);
  void SetSubtitleUri(const std::string& uri);
  void SetSubtitleFont(const std::string& font_desc);
  void SetChannelMixPreset(const std::string& preset);

  // Phase 3 — premium features
  void SetEqualizer(const std::vector<double>& bands);
  void SetVideoBalance(double brightness,
                       double contrast,
                       double saturation,
                       double hue);
  void SetAudioPassthrough(bool enabled);
  void SetChannelMixMatrix(int in_channels,
                           int out_channels,
                           const std::vector<double>& matrix);

  // Initializes the video player.
  void Init(flutter::BinaryMessenger* messenger);

 private:
  flutter::PluginRegistrarDesktop* m_registrar;
  std::string uri_;
  std::map<std::string, std::string> http_headers_;
  GLsizei width_{};
  GLsizei height_{};
  gint64 duration_{};
  bool has_video_{true};

  // Initial album art / metadata captured at discovery time. Forwarded to
  // Dart via the event channel as soon as the event sink is attached.
  std::vector<uint8_t> initial_album_art_;
  std::string initial_album_art_mime_;
  std::string title_;
  std::string artist_;
  std::string album_;
  std::string album_artist_;
  std::string genre_;
  int track_number_{0};
  std::string audio_codec_;
  int audio_channels_{0};
  int audio_sample_rate_{0};

  int64_t m_texture_id{};
  // The GL texture the frames are drawn into, on the GL path.  Its name is
  // not the texture id.
  uint32_t gl_texture_name_{};
  std::atomic<bool> m_valid = true;
  std::unique_ptr<flutter::GpuSurfaceTexture> gpu_surface_texture_;
  // Set when this GPU has a conversion budget and the shell takes a texture
  // that changes size: the GL frames then go to the engine through the lease,
  // which gl_texture_ asks for each one.  Shared, as vk_texture_ is.
  std::shared_ptr<GlFrameLease> gl_lease_;
  std::shared_ptr<flutter::TextureVariant> gl_texture_;
  int convert_id_{0};          // in the process's ConvertGroup
  bool resize_failed_{false};  // under gst_mutex_
  double stream_fps_{0};       // from the caps; under gst_mutex_
  // Before a frame is drawn, with the texture context current: takes on the
  // size it is to be converted at, and deletes textures no longer in use.
  void FitTarget();
  // After it, likewise: the engine may show it.
  void PublishTarget();
  // Vulkan backends: frames go to the engine as VkImage textures.  Shared
  // so the unregistration callback can own them until the engine is done.
  std::shared_ptr<VkFrameRing> vk_ring_;
  std::shared_ptr<flutter::TextureVariant> vk_texture_;
  // Set once the shell refuses Vulkan work (shutting down); under gst_mutex_.
  bool vk_stopped_{false};
  dmabuf_probe::EglCaps dmabuf_caps_;
  // Imports dma-buf frames in place of the upload (GL path); null when the
  // context cannot, or VIDEO_PLAYER_DMABUF=0.  Used under the texture context.
  std::unique_ptr<dmabuf_import::Importer> dmabuf_import_;
  // Set when OnSinkCaps routes I420 straight to the sink: frames
  // then arrive as I420, not the NV12 info_ describes.
  std::atomic<bool> sink_i420_{false};
  // The sink takes a Raspberry Pi HEVC decoder's column NV12 as it is: only
  // the dma-buf import draws it.
  std::atomic<bool> sink_column_{false};
  bool column_warned_{false};  // under gst_mutex_
  // The colorimetry of the frames as they reach the sink.  Not the
  // stream's: videoconvert picks its own for RGB or gray video, and a stream
  // may change it on the way.  Under gst_mutex_.
  GstVideoColorimetry frame_color_{};
  // Their size, which a stream may change too.  Under gst_mutex_.
  guint frame_width_{0};
  guint frame_height_{0};
  // The upload path's interleaved UV plane for an I420 frame.
  std::vector<uint8_t> uv_scratch_;
  // Set after dmabuf_caps_ is filled (GL setup, platform thread); read by the
  // streaming thread's probe before it reads dmabuf_caps_.
  std::atomic<bool> dmabuf_caps_ready_{false};

  // The raw format the sink bin delivers.
  static constexpr const char* kFrameFormat = "NV12";
  // True when |caps| carry the frame format, as system memory or dma-buf.
  static bool IsFrameFormat(const GstCaps* caps);

  GMainContext* context_;

  // Gst members
  GstElement* playbin_{};
  GstElement* pipeline_{};
  GstElement* sink_{};
  GstElement* hw_convert_{};
  GstElement* video_convert_{};
  GstElement* video_scale_{};
  // The size videoscale scales to: the frames' own.
  GstElement* size_filter_{};
  // Set while the bin's input is the sink itself.
  std::atomic<bool> direct_{false};
  // What fed the sink before OnSinkCaps pointed the bin's input straight at
  // it; null while frames go through the converters.  Streaming thread, and
  // teardown after it.
  GstPad* scale_src_{};
  // Columns and rows the decoder's frames have past the picture (640x368
  // frames for a 640x360 stream).  The frames keep them; what draws a frame
  // takes width_ x height_ of it.
  int pad_right_{};
  int pad_bottom_{};
  GstVideoInfo info_{};
  std::atomic<gint64> position_{0};
  // `rate_` starts at a sentinel (-2.0) so the first ApplyPlaybackSpeed
  // call always sends a real seek to the pipeline — otherwise a fresh
  // playbin can inherit a stray segment rate from a previous instance and
  // play the first second or two too fast before correcting itself.
  // Both fields are touched from the GLib main loop, the GStreamer
  // streaming thread (audio recovery / upgrade idle callbacks) and the
  // Flutter platform thread (Pigeon dispatchers), so they're atomic.
  std::atomic<double> rate_{-2.0};
  std::atomic<double> pending_rate_{1.0};
  GstBus* bus_{};
  // The bus watch attached to context_; destroyed in Dispose.
  GSource* bus_source_{};

  // Custom audio sink bin elements (audioconvert → audioresample →
  // capsfilter → real sink). Owned by the bin once added.  Built by the
  // constructor, then only used on context_'s thread.
  GstElement* audio_bin_{};
  GstElement* audio_convert_{};
  GstElement* audio_resample_{};
  GstElement* audio_scaletempo_{};  // time-stretch for playback rate changes
  GstElement* audio_capsfilter_{};
  GstElement* equalizer_{};     // optional, inserted on first SetEqualizer
  GstElement* frame_filter_{};  // sets what videoconvert converts to

  // What the app asked for, kept for a new audio sink.  Set on the platform
  // thread, and put into effect by OnSettings on context_'s thread.
  std::mutex settings_mutex_;
  AudioSettings audio_settings_;
  std::optional<VideoBalance> video_balance_;
  GSource* settings_source_{};
  // A picture setting changed while paused, and the paused frame has not been
  // drawn again with it yet.  Only on the thread of context_.
  bool redraw_due_{};
  // How long the settings wait before they look again at a pipeline that had
  // a state change or a seek in progress.
  static constexpr guint kSettingsRetryMs = 100;
  void ScheduleSettingsRetry();
  AudioSettings audio_applied_;                  // context_'s thread
  std::optional<VideoBalance> balance_applied_;  // the same
  void ScheduleSettings();
  static gboolean OnSettings(gpointer user_data);
  void ApplyAudioSettings(const AudioSettings& settings);
  void InsertEqualizer();
  void SetEqualizerBands(const std::vector<double>& bands);
  void SetBalance(const VideoBalance& balance);
  // The picture settings for the next frame drawn.  Any thread.
  dmabuf_import::Balance DrawBalance();
  std::mutex balance_mutex_;
  dmabuf_import::Balance draw_balance_;

  gulong handoff_handler_id_{};
  gulong preroll_handler_id_{};
  gulong on_bus_msg_id_{};
  gulong source_setup_id_{};

  std::atomic<GstState> target_state_{GST_STATE_PAUSED};

  gint n_video_{};
  gint current_video_{};
  // The GL context the shader and the dma-buf import live in; made on the
  // platform thread with the shader.
  std::unique_ptr<plugin_common::GlContext> gl_;
  std::unique_ptr<nv12::Shader> shader_;
  std::atomic<bool> is_looping_{};
  std::atomic<bool> is_buffering_{};
  gboolean is_live_{};
  double volume_ = 0.0;

  std::mutex gst_mutex_;
  std::mutex event_mutex_;

  std::atomic<bool> audio_upgraded_{false};
  std::atomic<bool> is_initialized_{false};
  // Prerolled, and whether the current sink was told so; event_mutex_.
  bool ready_{false};
  bool reported_ready_{false};
  // An error from before Dart listened, for the listen handler; event_mutex_.
  std::string pending_error_;
  void SetBuffering(bool buffering);

  // Dispose's two halves; each runs once, and the destructor runs whichever
  // is left.  ReleaseOnPlatform runs on the platform thread, ReleasePipeline
  // on context_ (or on the platform thread for a player that never got a bus
  // watch).
  void ReleaseOnPlatform();
  void ReleasePipeline();
  bool released_on_platform_{false};
  bool released_pipeline_{false};

  // udev monitor for audio device hotplug
  struct udev* udev_{};
  struct udev_monitor* udev_mon_{};
  GIOChannel* udev_channel_{};
  guint udev_watch_id_{};
  // GSource id for the pending OnAudioUpgrade idle callback (if any).
  // Tracked so it can be cancelled in StopAudioMonitor / Dispose to
  // prevent the callback from firing after `this` has been destroyed.
  guint audio_upgrade_idle_id_{};
  // Where the audio handed to the sink ends, in running time.  Written on the
  // streaming thread.
  std::atomic<gint64> audio_end_{0};
  static GstPadProbeReturn OnSinkAudio(GstPad* pad,
                                       GstPadProbeInfo* info,
                                       gpointer user_data);
  // A sink other than a sound server's may play to nothing and take the whole
  // clip at once.  After a pause it then waits for audio that never comes, and
  // the clip stays paused.  Until the sink has kept time for a while, check
  // that it is not far ahead; if it is, nobody hears it: go on without sound.
  static gboolean OnAudioPaceCheck(gpointer user_data);
  bool audio_keeps_time_{false};
  int audio_errors_{0};  // of sinks, since one last played
  int audio_ahead_count_{0};
  // Replaces the sink by a silent one.  Another is looked for on each play and
  // loop.
  void GoSilent();
  // The timer of OnAudioStallCheck or OnAudioPaceCheck, and the position it
  // last saw.  context_'s thread, as is the sink's name.
  GSource* audio_stall_source_{};
  gint64 audio_stall_position_{-1};
  std::string audio_sink_name_;
  void StartAudioMonitor();
  // Looks for an audio sink again, on context_'s thread.
  void ScheduleAudioUpgrade();
  void StopAudioMonitor();
  static gboolean OnUdevEvent(GIOChannel* channel,
                              GIOCondition cond,
                              gpointer user_data);

  void ApplyPlaybackSpeed();
  void OnPlaybackEnded();
  static gboolean OnAudioUpgrade(gpointer user_data);
  // Runs |change| with the pipeline in READY, where elements can be added or
  // replaced, and goes on from the same position.  context_'s thread.
  void Restart(const std::function<void()>& change);
  // Decodes the paused picture again, so that it is drawn with its new
  // picture settings.  context_'s thread.
  void Redraw();
  // Where Restart or Redraw will go on from, or -1.  Meanwhile this is the
  // position: the pipeline has none, and could not take a seek.
  std::mutex restart_mutex_;
  gint64 restart_position_{-1};
  // The last seek asked for while another was in progress, or -1.  The same
  // mutex.
  gint64 next_seek_{-1};
  gint64 seek_started_{};  // monotonic time; the same mutex
  void Seek(gint64 position);
  void OnAsyncDone();  // the pipeline has the first frame after a seek
  std::atomic<bool> skip_frames_{false};
  // A sound server's sink waits for good, and says nothing, when its output
  // goes away.  Once a second while playing on one: if the position stands
  // still and the server has no output, go on without sound.
  void StartAudioStallCheck();
  void StopAudioStallCheck();
  static gboolean OnAudioStallCheck(gpointer user_data);
  static void OnMediaInitialized();
  void OnMediaStateChange(GstState state);
  void OnMediaError(GstMessage* msg);
  void OnMediaDurationChange();
  // The pipeline reached PAUSED for the first time (context_'s thread): shows
  // the first frame and reports the player ready.
  void OnPrerolled();
  // Tell Dart once per listener, now or when it listens.
  void ReportReady();
  void ReportError(const std::string& message);
  void SendInitialized();
  // Metadata, album art and audio stream info.
  void SendMediaInfo();
  void SendMediaMetadata();
  void SendAlbumArt(const std::vector<uint8_t>& bytes, const std::string& mime);
  void SendAudioInfo();

  // Build the audio sink bin (audioconvert → audioresample → capsfilter →
  // real sink). Returns nullptr on failure.
  GstElement* BuildAudioSinkBin();

  // Bus tag handling: extract embedded GST_TAG_IMAGE on the fly.
  void HandleAlbumArt(GstSample* sample);

  static void OnTag(const GstTagList* list,
                    const gchar* tag,
                    gpointer user_data);

  // Connected to playbin's `source-setup` signal so souphttpsrc / rtspsrc
  // properties (timeout, user-agent, proxy, latency, …) can be configured
  // before the source is linked.
  static void OnSourceSetup(GstElement* playbin,
                            GstElement* source,
                            gpointer user_data);

  // The Surface Descriptor sent to Flutter when a texture frame is available.
  FlutterDesktopGpuSurfaceDescriptor m_descriptor{};

  // A mutex is used to synchronize access to the texture descriptor.
  std::mutex buffer_mutex_;

  // The internal Flutter event channel instance.
  std::unique_ptr<flutter::EventChannel<flutter::EncodableValue>>
      event_channel_;

  // The internal Flutter event sink instance, used to send events to the Dart
  // side.
  // Shared so a send can run without event_mutex_: a send from a GStreamer or
  // GLib thread waits for the platform thread, which takes event_mutex_ to
  // attach or drop the sink.  A sink replaced meanwhile lives until that send
  // is done with it.
  std::shared_ptr<flutter::EventSink<flutter::EncodableValue>> event_sink_;

  // The current sink, or null; taken under event_mutex_, used without it.
  std::shared_ptr<flutter::EventSink<flutter::EncodableValue>>
  CurrentEventSink() {
    std::lock_guard event_lock(event_mutex_);
    return event_sink_;
  }

  /**
   * @brief Callback called when fakesink receives new frame data
   * @param[in] fakesink No use
   * @param[in] buffer Pointer to New frame data
   * @param[in] pad No use
   * @param[in,out] user_data Pointer to User data
   * @return void
   * @relation
   * flutter
   */
  // Logs whether the decoder's first frame could be imported as a dma-buf
  // (GL path; see dmabuf_probe.h).  Removes itself once it has reported.
  static GstPadProbeReturn OnFirstBuffer(GstPad* pad,
                                         GstPadProbeInfo* info,
                                         gpointer user_data);

  // Closes the device of a v4l2convert that is out of the path, for other
  // players: some devices take one user at a time.
  void ReleaseHwConvert() const;

  // Puts the converters back in the path of a stream whose new frames cannot
  // go straight to the sink.  Streaming thread.
  void ConvertAgain(GstGhostPad* bin_sink);

  static GstPadProbeReturn OnSinkCaps(GstPad* pad,
                                      GstPadProbeInfo* info,
                                      gpointer user_data);

  // Keeps frame_color_ up to date.
  static GstPadProbeReturn OnFrameCaps(GstPad* pad,
                                       GstPadProbeInfo* info,
                                       gpointer user_data);

  // Says that frames may come with a GstVideoMeta, which fakesink does not:
  // without it a V4L2 decoder whose planes are not laid out as GStreamer
  // would copies every frame out of its dma-buf.  Also gives the decoder its
  // frames back when it asks.
  static GstPadProbeReturn OnFrameAllocation(GstPad* pad,
                                             GstPadProbeInfo* info,
                                             gpointer user_data);

  // Lets go of the decoder's frames the dma-buf import holds.  The picture is
  // a texture of its own and stays.  Streaming thread.
  void ReleaseFrames();

  // Tells videoconvert the colors of frames whose caps do not, see
  // dmabuf_import::FillColorimetry, and sets what it converts to, and that
  // videoscale leaves the size alone.
  static GstPadProbeReturn OnConvertCaps(GstPad* pad,
                                         GstPadProbeInfo* info,
                                         gpointer user_data);

  // Answers for videoconvert while frames go straight to the sink.  Otherwise
  // lists the frame format first in the bin's answer to a caps query, so a
  // decoder that can produce it picks it over a format only v4l2convert takes.
  static GstPadProbeReturn OnSinkCapsQuery(GstPad* pad,
                                           GstPadProbeInfo* info,
                                           gpointer user_data);

  static void handoff_handler(GstElement* fakesink,
                              GstBuffer* buffer,
                              GstPad* pad,
                              void* user_data);

  // Draws |buffer| into the texture, under gst_mutex_.
  static void DrawFrame(VideoPlayer* obj, GstBuffer* buffer);

  static gboolean OnBusMessage(GstBus* bus, GstMessage* msg, void* user_data);

  /**
   * @brief Prepare
   * @param[in,out] user_data Pointer to User data
   * @return void
   * @relation
   * flutter
   */
  static void prepare(VideoPlayer* user_data);
};
}  // namespace video_player_linux
