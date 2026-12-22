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

#ifndef PLUGINS_VIDEO_PLAYER_LINUX_PLUGIN_H_
#define PLUGINS_VIDEO_PLAYER_LINUX_PLUGIN_H_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_homescreen.h>

#include "flutter_desktop_plugin_registrar.h"
#include "media_discovery.h"
#include "messages.g.h"
#include "video_player.h"

namespace video_player_linux {

#define GSTREAMER_DEBUG 1

class VideoPlayerPlugin final : public flutter::Plugin,
                                public LinuxVideoPlayerApi {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarDesktop* registrar);

  explicit VideoPlayerPlugin(flutter::PluginRegistrarDesktop* registrar);

  ~VideoPlayerPlugin() override;

  // Disallow copy and assign.
  VideoPlayerPlugin(const VideoPlayerPlugin&) = delete;
  VideoPlayerPlugin& operator=(const VideoPlayerPlugin&) = delete;

  // VideoPlayerApi methods.
  std::optional<FlutterError> Initialize() override;
  void Create(const std::string* asset,
              const std::string* uri,
              const flutter::EncodableMap& http_headers,
              std::function<void(ErrorOr<int64_t> reply)> result) override;
  std::optional<FlutterError> Dispose(int64_t texture_id) override;
  std::optional<FlutterError> SetLooping(int64_t texture_id,
                                         bool is_looping) override;
  std::optional<FlutterError> SetVolume(int64_t texture_id,
                                        double volume) override;
  std::optional<FlutterError> SetPlaybackSpeed(int64_t texture_id,
                                               double speed) override;
  std::optional<FlutterError> Play(int64_t texture_id) override;
  ErrorOr<int64_t> GetPosition(int64_t texture_id) override;
  std::optional<FlutterError> SeekTo(int64_t texture_id,
                                     int64_t position) override;
  std::optional<FlutterError> Pause(int64_t texture_id) override;

  // Phase 1 — audio control surface.
  ErrorOr<int64_t> GetAudioTrackCount(int64_t texture_id) override;
  std::optional<FlutterError> SetAudioTrack(int64_t texture_id,
                                            int64_t track_index) override;
  std::optional<FlutterError> SetOutputChannels(int64_t texture_id,
                                                int64_t channels) override;
  std::optional<FlutterError> SetMute(int64_t texture_id, bool mute) override;
  ErrorOr<bool> IsAudioOnly(int64_t texture_id) override;

  // Phase 2 — quality & tuning.
  std::optional<FlutterError> SetScaleMethod(int64_t texture_id,
                                             int64_t method) override;
  std::optional<FlutterError> SetAVOffset(int64_t texture_id,
                                          int64_t offset_ms) override;
  std::optional<FlutterError> SetSubtitlesEnabled(int64_t texture_id,
                                                  bool enabled) override;
  ErrorOr<int64_t> GetSubtitleTrackCount(int64_t texture_id) override;
  std::optional<FlutterError> SetSubtitleTrack(int64_t texture_id,
                                               int64_t track_index) override;
  std::optional<FlutterError> SetSubtitleUri(int64_t texture_id,
                                             const std::string& uri) override;
  std::optional<FlutterError> SetSubtitleFont(
      int64_t texture_id,
      const std::string& font_desc) override;
  std::optional<FlutterError> SetChannelMixPreset(
      int64_t texture_id,
      const std::string& preset) override;

  // Phase 3 — premium features.
  std::optional<FlutterError> SetEqualizer(
      int64_t texture_id,
      const flutter::EncodableList& bands) override;
  std::optional<FlutterError> SetVideoBalance(int64_t texture_id,
                                              double brightness,
                                              double contrast,
                                              double saturation,
                                              double hue) override;
  std::optional<FlutterError> SetAudioPassthrough(int64_t texture_id,
                                                  bool enabled) override;
  std::optional<FlutterError> SetChannelMixMatrix(
      int64_t texture_id,
      int64_t in_channels,
      int64_t out_channels,
      const flutter::EncodableList& matrix) override;

 private:
  // A list of all the video players instantiated by this plugin.
  std::map<int64_t, std::unique_ptr<VideoPlayer>> videoPlayers;

  flutter::PluginRegistrarDesktop* registrar_{};

  using CreateResult = std::function<void(ErrorOr<int64_t> reply)>;

  // One create() from the call to its reply.
  struct CreateRequest {
    std::string uri;
    std::map<std::string, std::string> http_headers;
    CreateResult result;
  };

  // A probe the worker has finished, on its way to the platform thread.
  struct Discovered {
    uint64_t id{0};
    bool found{false};
    MediaInfo info;
  };

  // Turns the arguments of create() into what to play.  Returns the error to
  // reply with when they name nothing playable.
  std::optional<FlutterError> ResolveSource(
      const std::string* asset,
      const std::string* uri,
      const flutter::EncodableMap& http_headers,
      CreateRequest& request) const;

  // Builds the player for a probed source and returns the reply to create().
  // Platform thread.
  ErrorOr<int64_t> FinishCreate(CreateRequest& request,
                                bool found,
                                const MediaInfo& info);

  // Replies to every create() whose probe has finished.  Platform thread.
  void FinishDiscovered();

  // Replies with an error to every create() still waiting and stops their
  // probes.  Platform thread.
  void CancelPendingCreates();

  // The task the worker posts to the platform thread; |user_data| is token_.
  static void OnPlatformTask(void* user_data);

  // create() calls waiting for their probe, by request id.  Platform thread
  // only.
  std::map<uint64_t, CreateRequest> pending_;
  uint64_t next_request_{1};

  // Finished probes, written by the worker's thread.
  std::mutex discovered_mutex_;
  std::vector<Discovered> discovered_;

  // Names this plugin to OnPlatformTask, which may run after it is gone.
  uintptr_t token_{0};

  // Started by the first create() that can be answered later.  Last, so its
  // thread ends before anything it writes to.
  std::unique_ptr<DiscoveryWorker> worker_;
};

}  // namespace video_player_linux

#endif  // PLUGINS_VIDEO_PLAYER_LINUX_PLUGIN_H_
