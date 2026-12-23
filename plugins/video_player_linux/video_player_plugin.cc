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

#include "video_player_plugin.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <cstring>

#include <ihs/platform_view.h>

#include "media_discovery.h"
#include "messages.g.h"
#include "plugins/common/glib/main_loop.h"
#include "video_player.h"

namespace video_player_linux {

namespace {

// The plugins that can still take a task on the platform thread, by token.
// A task posted for a plugin that has since gone finds nothing here.
std::mutex g_plugins_mutex;
std::map<uintptr_t, VideoPlayerPlugin*> g_plugins;
uintptr_t g_next_token = 1;

// Whether work can be handed back to this thread later.  It cannot with a
// shell that predates the call, or one built without the compositor.
bool CanPostToPlatformThread() {
  return ihs_pv_post_platform_task != nullptr &&
         ihs_pv_is_platform_thread != nullptr &&
         ihs_pv_is_platform_thread() == 1;
}

}  // namespace

// static
void VideoPlayerPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarDesktop* registrar) {
  auto plugin = std::make_unique<VideoPlayerPlugin>(registrar);
  SetUp(registrar->messenger(), plugin.get());
  registrar->AddPlugin(std::move(plugin));
}

VideoPlayerPlugin::~VideoPlayerPlugin() {
  {
    const std::lock_guard lock(g_plugins_mutex);
    g_plugins.erase(token_);
  }
  // Joins the worker, so nothing writes to this plugin from here on.  The
  // create() calls still waiting get no reply: the messenger is going too.
  worker_.reset();
  for (auto& [id, player] : videoPlayers) {
    VideoPlayer::Dispose(std::move(player));
  }
}

VideoPlayerPlugin::VideoPlayerPlugin(flutter::PluginRegistrarDesktop* registrar)
    : registrar_(registrar) {
  // GStreamer lib only needs to be initialized once.  Calling it multiple times
  // is fine.
  gst_init(nullptr, nullptr);

  // start the main loop if not already running
  plugin_common_glib::MainLoop::GetInstance();

  const std::lock_guard lock(g_plugins_mutex);
  token_ = g_next_token++;
  g_plugins.emplace(token_, this);
}

std::optional<FlutterError> VideoPlayerPlugin::Initialize() {
  CancelPendingCreates();
  for (auto& [id, player] : videoPlayers) {
    VideoPlayer::Dispose(std::move(player));
  }
  videoPlayers.clear();
  return std::nullopt;
}

static bool is_allowed_uri_scheme(const std::string& uri) {
  static constexpr std::array<const char*, 4> kAllowedSchemes = {
      "file://", "http://", "https://", "rtsp://"};
  return std::any_of(kAllowedSchemes.begin(), kAllowedSchemes.end(),
                     [&uri](const char* scheme) {
                       return uri.compare(0, strlen(scheme), scheme) == 0;
                     });
}

static bool has_header_injection(const std::string& value) {
  return value.find('\r') != std::string::npos ||
         value.find('\n') != std::string::npos ||
         value.find('\0') != std::string::npos;
}

std::optional<FlutterError> VideoPlayerPlugin::ResolveSource(
    const std::string* asset,
    const std::string* uri,
    const flutter::EncodableMap& http_headers,
    CreateRequest& request) const {
  std::string asset_to_load;
  std::map<std::string, std::string> http_headers_;

  if (asset && !asset->empty()) {
    asset_to_load = "file://";
    std::filesystem::path path;
    if (asset->c_str()[0] == '/') {
      path /= asset->c_str();
    } else {
      path = std::filesystem::absolute(registrar_->flutter_asset_folder());
      IHS_DEBUG("path: [{}]", path.c_str());
      path /= asset->c_str();
    }
    // Ensure the path is absolute so the file:// URI is valid.
    path = std::filesystem::absolute(path);
    if (!exists(path)) {
      ihs::log::error("[VideoPlayer] Asset Path does not exist. {}",
                      path.c_str());
      return FlutterError("asset_load_failed", "Asset Path does not exist.");
    }
    asset_to_load += path.c_str();
  } else if (uri && !uri->empty()) {
    if (!is_allowed_uri_scheme(*uri)) {
      ihs::log::error("[VideoPlayer] Unsupported URI scheme: {}", *uri);
      return FlutterError("uri_load_failed",
                          "URI scheme not allowed. "
                          "Supported: file, http, https, rtsp");
    }
    asset_to_load = *uri;

    for (const auto& [key, value] : http_headers) {
      if (std::holds_alternative<std::string>(key) &&
          std::holds_alternative<std::string>(value)) {
        const auto& k = std::get<std::string>(key);
        const auto& v = std::get<std::string>(value);
        if (has_header_injection(k) || has_header_injection(v)) {
          ihs::log::error(
              "[VideoPlayer] Rejected HTTP header with control characters");
          return FlutterError("invalid_headers",
                              "HTTP header contains invalid characters");
        }
        http_headers_[k] = v;
      }
    }
  } else {
    return FlutterError("not_implemented", "Set either an asset or a uri");
  }

  IHS_DEBUG("[VideoPlayer] asset: {}", asset_to_load);

  request.uri = std::move(asset_to_load);
  request.http_headers = std::move(http_headers_);
  return std::nullopt;
}

void VideoPlayerPlugin::Create(
    const std::string* asset,
    const std::string* uri,
    const flutter::EncodableMap& http_headers,
    std::function<void(ErrorOr<int64_t> reply)> result) {
  CreateRequest request;
  if (auto error = ResolveSource(asset, uri, http_headers, request)) {
    result(std::move(*error));
    return;
  }

  if (!CanPostToPlatformThread()) {
    // Nothing can bring the answer back to this thread, so wait for it here
    // as before.
    static bool logged = false;
    if (!logged) {
      logged = true;
      ihs::log::info(
          "[VideoPlayer] create waits for the media probe on the platform "
          "thread: this shell cannot post work back to it");
    }
    MediaInfo info;
    const bool found = DiscoverMedia(request.uri.c_str(), info);
    result(FinishCreate(request, found, info));
    return;
  }

  if (!worker_) {
    worker_ = std::make_unique<DiscoveryWorker>(
        [this](const uint64_t id, const bool found, MediaInfo info) {
          {
            const std::lock_guard lock(discovered_mutex_);
            discovered_.push_back({id, found, std::move(info)});
          }
          // The token is not a pointer, so a task the shell drops at
          // shutdown, or runs after this plugin is gone, costs nothing.
          // NOLINTNEXTLINE(performance-no-int-to-ptr)
          auto* const token = reinterpret_cast<void*>(token_);
          if (ihs_pv_post_platform_task(&OnPlatformTask, token) != IHS_PV_OK) {
            IHS_DEBUG("[VideoPlayer] The engine is gone; create gets no reply");
          }
        });
  }
  const uint64_t id = next_request_++;
  std::string url = request.uri;
  request.result = std::move(result);
  pending_.emplace(id, std::move(request));
  worker_->Submit(id, std::move(url));
}

// static
void VideoPlayerPlugin::OnPlatformTask(void* user_data) {
  VideoPlayerPlugin* plugin = nullptr;
  {
    const std::lock_guard lock(g_plugins_mutex);
    const auto it = g_plugins.find(reinterpret_cast<uintptr_t>(user_data));
    if (it != g_plugins.end()) {
      plugin = it->second;
    }
  }
  // The plugin is destroyed on this thread, so it cannot go between the
  // lookup and the call.
  if (plugin) {
    plugin->FinishDiscovered();
  }
}

void VideoPlayerPlugin::FinishDiscovered() {
  std::vector<Discovered> discovered;
  {
    const std::lock_guard lock(discovered_mutex_);
    discovered.swap(discovered_);
  }
  for (auto& [id, found, info] : discovered) {
    const auto it = pending_.find(id);
    if (it == pending_.end()) {
      continue;  // cancelled, and already answered
    }
    CreateRequest request = std::move(it->second);
    pending_.erase(it);
    request.result(FinishCreate(request, found, info));
  }
}

void VideoPlayerPlugin::CancelPendingCreates() {
  if (worker_) {
    worker_->CancelAll();
  }
  {
    const std::lock_guard lock(discovered_mutex_);
    discovered_.clear();
  }
  std::map<uint64_t, CreateRequest> pending;
  pending.swap(pending_);
  for (auto& [id, request] : pending) {
    request.result(FlutterError("create_cancelled",
                                "The players were reset before this one "
                                "was created"));
  }
}

ErrorOr<int64_t> VideoPlayerPlugin::FinishCreate(CreateRequest& request,
                                                 const bool found,
                                                 const MediaInfo& info) {
  // Nothing may escape: this also runs as a task on the platform thread,
  // where nothing would turn an exception into a reply.
  try {
    if (!found) {
      return FlutterError("media_info_failed", "No playable streams found");
    }
    if (info.has_video && (info.width <= 0 || info.height <= 0 ||
                           info.width > 16384 || info.height > 16384)) {
      return FlutterError("video_info_failed", "Invalid video dimensions");
    }

    auto player = std::make_unique<VideoPlayer>(
        registrar_, request.uri, std::move(request.http_headers), info);

    if (!player->IsValid()) {
      return FlutterError("player_init_failed",
                          "Video player could not be initialized");
    }

    player->Init(registrar_->messenger());

    auto texture_id = player->GetTextureId();

    videoPlayers.insert(std::make_pair(texture_id, std::move(player)));

    return texture_id;
  } catch (const std::exception& e) {
    return FlutterError("uri_load_failed", e.what());
  }
}

std::optional<FlutterError> VideoPlayerPlugin::Dispose(
    const int64_t texture_id) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  if (searchPlayer == videoPlayers.end()) {
    return FlutterError("player_not_found", "This player ID was not found");
  }
  if (searchPlayer->second->IsValid()) {
    VideoPlayer::Dispose(std::move(searchPlayer->second));
    videoPlayers.erase(searchPlayer);
  }

  return {};
}

std::optional<FlutterError> VideoPlayerPlugin::SetLooping(
    const int64_t texture_id,
    const bool is_looping) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  if (searchPlayer == videoPlayers.end()) {
    return FlutterError("player_not_found", "This player ID was not found");
  }
  if (searchPlayer->second->IsValid()) {
    searchPlayer->second->SetLooping(is_looping);
  }

  return {};
}

std::optional<FlutterError> VideoPlayerPlugin::SetVolume(
    const int64_t texture_id,
    const double volume) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  if (searchPlayer == videoPlayers.end()) {
    return FlutterError("player_not_found", "This player ID was not found");
  }
  if (searchPlayer->second->IsValid()) {
    searchPlayer->second->SetVolume(volume);
  }

  return {};
}

std::optional<FlutterError> VideoPlayerPlugin::SetPlaybackSpeed(
    const int64_t texture_id,
    const double speed) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  if (searchPlayer == videoPlayers.end()) {
    return FlutterError("player_not_found", "This player ID was not found");
  }
  if (searchPlayer->second->IsValid()) {
    searchPlayer->second->SetPlaybackSpeed(speed);
  }

  return {};
}

std::optional<FlutterError> VideoPlayerPlugin::Play(const int64_t texture_id) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  if (searchPlayer == videoPlayers.end()) {
    return FlutterError("player_not_found", "This player ID was not found");
  }
  if (searchPlayer->second->IsValid()) {
    searchPlayer->second->Play();
  }

  return {};
}

ErrorOr<int64_t> VideoPlayerPlugin::GetPosition(const int64_t texture_id) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  int64_t position = 0;
  if (searchPlayer != videoPlayers.end()) {
    if (const std::unique_ptr<VideoPlayer>& player = searchPlayer->second;
        player->IsValid()) {
      position = player->GetPosition();
      //      player->SendBufferingUpdate();
    }
  }
  return position;
}

std::optional<FlutterError> VideoPlayerPlugin::SeekTo(const int64_t texture_id,
                                                      const int64_t position) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  if (searchPlayer == videoPlayers.end()) {
    return FlutterError("player_not_found", "This player ID was not found");
  }
  if (searchPlayer->second->IsValid()) {
    searchPlayer->second->SeekTo(position);
  }

  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::Pause(const int64_t texture_id) {
  const auto searchPlayer = videoPlayers.find(texture_id);
  if (searchPlayer == videoPlayers.end()) {
    return FlutterError("player_not_found", "This player ID was not found");
  }
  if (searchPlayer->second->IsValid()) {
    searchPlayer->second->Pause();
  }

  return std::nullopt;
}

// ────────────────────────────────────────────────────────────────────────────
// Phase 1 dispatch — audio control surface
// ────────────────────────────────────────────────────────────────────────────

ErrorOr<int64_t> VideoPlayerPlugin::GetAudioTrackCount(
    const int64_t texture_id) {
  const auto it = videoPlayers.find(texture_id);
  if (it == videoPlayers.end())
    return FlutterError("player_not_found", "This player ID was not found");
  return static_cast<int64_t>(it->second->GetAudioTrackCount());
}

std::optional<FlutterError> VideoPlayerPlugin::SetAudioTrack(
    const int64_t texture_id,
    const int64_t track_index) {
  const auto it = videoPlayers.find(texture_id);
  if (it == videoPlayers.end())
    return FlutterError("player_not_found", "This player ID was not found");
  it->second->SetAudioTrack(static_cast<int>(track_index));
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetOutputChannels(
    const int64_t texture_id,
    const int64_t channels) {
  const auto it = videoPlayers.find(texture_id);
  if (it == videoPlayers.end())
    return FlutterError("player_not_found", "This player ID was not found");
  it->second->SetOutputChannels(static_cast<int>(channels));
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetMute(const int64_t texture_id,
                                                       const bool mute) {
  const auto it = videoPlayers.find(texture_id);
  if (it == videoPlayers.end())
    return FlutterError("player_not_found", "This player ID was not found");
  it->second->SetMute(mute);
  return std::nullopt;
}

ErrorOr<bool> VideoPlayerPlugin::IsAudioOnly(const int64_t texture_id) {
  const auto it = videoPlayers.find(texture_id);
  if (it == videoPlayers.end())
    return FlutterError("player_not_found", "This player ID was not found");
  return it->second->IsAudioOnly();
}

// ────────────────────────────────────────────────────────────────────────────
// Phase 2 dispatch — quality & tuning
// ────────────────────────────────────────────────────────────────────────────

#define VPL_LOOKUP(id)                   \
  const auto it = videoPlayers.find(id); \
  if (it == videoPlayers.end())          \
  return FlutterError("player_not_found", "This player ID was not found")

std::optional<FlutterError> VideoPlayerPlugin::SetScaleMethod(
    const int64_t texture_id,
    const int64_t method) {
  VPL_LOOKUP(texture_id);
  it->second->SetScaleMethod(static_cast<int>(method));
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetAVOffset(
    const int64_t texture_id,
    const int64_t offset_ms) {
  VPL_LOOKUP(texture_id);
  it->second->SetAVOffset(offset_ms);
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetSubtitlesEnabled(
    const int64_t texture_id,
    const bool enabled) {
  VPL_LOOKUP(texture_id);
  it->second->SetSubtitlesEnabled(enabled);
  return std::nullopt;
}

ErrorOr<int64_t> VideoPlayerPlugin::GetSubtitleTrackCount(
    const int64_t texture_id) {
  VPL_LOOKUP(texture_id);
  return static_cast<int64_t>(it->second->GetSubtitleTrackCount());
}

std::optional<FlutterError> VideoPlayerPlugin::SetSubtitleTrack(
    const int64_t texture_id,
    const int64_t track_index) {
  VPL_LOOKUP(texture_id);
  it->second->SetSubtitleTrack(static_cast<int>(track_index));
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetSubtitleUri(
    const int64_t texture_id,
    const std::string& uri) {
  VPL_LOOKUP(texture_id);
  // Apply the same scheme allowlist used for the main media URI so a
  // hostile caller can't smuggle a subtitle load through gio:// or
  // similar back-channels.
  if (!uri.empty() && !is_allowed_uri_scheme(uri)) {
    return FlutterError("invalid_subtitle_uri",
                        "Subtitle URI scheme not allowed. "
                        "Supported: file, http, https, rtsp");
  }
  it->second->SetSubtitleUri(uri);
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetSubtitleFont(
    const int64_t texture_id,
    const std::string& font_desc) {
  VPL_LOOKUP(texture_id);
  it->second->SetSubtitleFont(font_desc);
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetChannelMixPreset(
    const int64_t texture_id,
    const std::string& preset) {
  VPL_LOOKUP(texture_id);
  it->second->SetChannelMixPreset(preset);
  return std::nullopt;
}

// ────────────────────────────────────────────────────────────────────────────
// Phase 3 dispatch — premium features
// ────────────────────────────────────────────────────────────────────────────

static std::vector<double> EncodableListToDoubles(
    const flutter::EncodableList& list) {
  std::vector<double> out;
  out.reserve(list.size());
  for (const auto& v : list) {
    if (std::holds_alternative<double>(v)) {
      out.push_back(std::get<double>(v));
    } else if (std::holds_alternative<int32_t>(v)) {
      out.push_back(static_cast<double>(std::get<int32_t>(v)));
    } else if (std::holds_alternative<int64_t>(v)) {
      out.push_back(static_cast<double>(std::get<int64_t>(v)));
    } else {
      out.push_back(0.0);
    }
  }
  return out;
}

std::optional<FlutterError> VideoPlayerPlugin::SetEqualizer(
    const int64_t texture_id,
    const flutter::EncodableList& bands) {
  VPL_LOOKUP(texture_id);
  it->second->SetEqualizer(EncodableListToDoubles(bands));
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetVideoBalance(
    const int64_t texture_id,
    const double brightness,
    const double contrast,
    const double saturation,
    const double hue) {
  VPL_LOOKUP(texture_id);
  it->second->SetVideoBalance(brightness, contrast, saturation, hue);
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetAudioPassthrough(
    const int64_t texture_id,
    const bool enabled) {
  VPL_LOOKUP(texture_id);
  it->second->SetAudioPassthrough(enabled);
  return std::nullopt;
}

std::optional<FlutterError> VideoPlayerPlugin::SetChannelMixMatrix(
    const int64_t texture_id,
    const int64_t in_channels,
    const int64_t out_channels,
    const flutter::EncodableList& matrix) {
  VPL_LOOKUP(texture_id);
  it->second->SetChannelMixMatrix(static_cast<int>(in_channels),
                                  static_cast<int>(out_channels),
                                  EncodableListToDoubles(matrix));
  return std::nullopt;
}

#undef VPL_LOOKUP

}  // namespace video_player_linux