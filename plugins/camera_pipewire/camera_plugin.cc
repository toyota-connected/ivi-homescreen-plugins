/*
 * Copyright 2020-2025 Toyota Connected North America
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

#include "camera_plugin.h"

#include <charconv>
#include <cmath>
#include <string_view>
#include <utility>

#include <fmt/format.h>

#include "camera/camera_names.h"
#include "camera_stream.h"
#include "logging/logging.h"
#include "pipewire_graph.h"
#include "pipewire_sound.h"

namespace camera_plugin {

// The cameras PipeWire lists now, for naming them.
static std::vector<CameraNode> ListCameraNodes() {
  std::vector<CameraNode> nodes;
  for (const NodeInfo& node : pipewire_graph::instance().getCameraNodes()) {
    nodes.push_back({node.id, node.name, node.description});
  }
  return nodes;
}

// Where |node|'s camera is, from its PipeWire device, and that device's API in
// |api|, which is left as it is where there is none.
static CameraPlacement PlaceNode(const NodeInfo& node, std::string* api) {
  if (!node.device_id) {
    return {};
  }
  const auto props =
      pipewire_graph::instance().getDeviceProperties(*node.device_id);
  if (!props) {
    return {};
  }
  const auto value = [&props](const char* key) -> std::string_view {
    const auto it = props->find(key);
    return it != props->end() ? std::string_view(it->second)
                              : std::string_view();
  };
  *api = value("device.api");
  return PlaceCamera(value("api.libcamera.location"),
                     value("api.libcamera.rotation"));
}

void CameraPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarDesktop* registrar) {
  auto plugin = std::make_unique<CameraPlugin>(registrar);
  SetUp(registrar->messenger(), plugin.get());
  registrar->AddPlugin(std::move(plugin));
}

CameraPlugin::CameraPlugin(flutter::PluginRegistrarDesktop* registrar)
    : CameraHost(registrar) {
  if (!pipewire_graph::instance().initialize()) {
    ihs::log::error("failed to initialize PipeWire manager!");
  }
}

CameraPlugin::~CameraPlugin() {
  // The streams stop on the PipeWire loop, so they go before it does.
  Close();
  pipewire_graph::instance().shutdown();
}

bool CameraPlugin::Connect() {
  auto& mgr = pipewire_graph::instance();
  if (mgr.lost()) {
    // They are on the connection that is about to go.
    StopAll();
    mgr.shutdown();
  }
  return mgr.initialize();
}

std::vector<CameraHost::Camera> CameraPlugin::ListCameras() {
  auto& mgr = pipewire_graph::instance();
  // The server may have started, or started again, after the shell.
  if (Connect() && !mgr.waitForFirstList()) {
    ihs::log::error("[camera_plugin] PipeWire does not answer.");
  }
  const std::vector<NodeInfo> nodes = mgr.getCameraNodes();
  std::vector<CameraNode> cameras;
  cameras.reserve(nodes.size());
  for (const NodeInfo& node : nodes) {
    cameras.push_back({node.id, node.name, node.description});
  }
  const std::vector<NamedCamera> named = NameCameras(cameras);
  std::vector<Camera> list;
  list.reserve(named.size());
  for (size_t i = 0; i < named.size(); ++i) {
    std::string api = "no device";
    const CameraPlacement placement = PlaceNode(nodes[i], &api);
    ihs::log::debug("[camera_plugin] node {}: {}, {}", named[i].id,
                    named[i].name, api);
    list.push_back({std::to_string(named[i].id), named[i].name, placement});
  }
  return list;
}

std::optional<CameraHost::Camera> CameraPlugin::FindCameraNamed(
    const std::string& name) {
  auto& mgr = pipewire_graph::instance();
  if (!Connect() || !mgr.waitForFirstList()) {
    return std::nullopt;
  }
  // The name availableCameras gave, or a node number.
  const auto id = FindCamera(ListCameraNodes(), name);
  if (!id) {
    return std::nullopt;
  }
  Camera camera{std::to_string(*id), name, {}};
  for (const NodeInfo& node : mgr.getCameraNodes()) {
    if (node.id == *id) {
      std::string api;
      camera.placement = PlaceNode(node, &api);
    }
  }
  return camera;
}

std::optional<std::vector<CameraOffer>> CameraPlugin::Offers(
    const std::string& id) {
  uint32_t node = 0;
  const char* const end = id.data() + id.size();
  const auto parsed = std::from_chars(id.data(), end, node);
  auto& mgr = pipewire_graph::instance();
  if (parsed.ec != std::errc() || parsed.ptr != end || !Connect() ||
      !mgr.waitForFirstList()) {
    return std::nullopt;
  }
  return mgr.getCameraOffers(node);
}

std::shared_ptr<CameraView> CameraPlugin::MakeView(const std::string& id,
                                                   const CameraMode& mode) {
  return std::make_shared<camera_stream>(registrar()->texture_registrar(), id,
                                         mode);
}

std::unique_ptr<SoundSource> CameraPlugin::MakeSound() {
  return std::make_unique<PipewireSound>();
}

std::optional<std::vector<Control>> CameraPlugin::Controls(
    const int64_t texture_id,
    uint32_t* node) {
  const auto view = FindView(texture_id);
  if (!view) {
    return std::nullopt;
  }
  const std::string id = view->camera_id();
  uint32_t parsed = 0;
  if (const auto [ptr, ec] =
          std::from_chars(id.data(), id.data() + id.size(), parsed);
      ec != std::errc() || ptr != id.data() + id.size()) {
    return std::nullopt;
  }
  *node = parsed;
  auto& mgr = pipewire_graph::instance();
  auto controls = Connect() ? mgr.getNodeControls(parsed) : std::nullopt;
  return controls ? std::move(*controls) : std::vector<Control>{};
}

std::optional<ControlRange> CameraPlugin::ZoomRange(const int64_t texture_id,
                                                    uint32_t* node) {
  const auto controls = Controls(texture_id, node);
  if (!controls) {
    return std::nullopt;
  }
  if (const Control* zoom =
          FindControl(*controls, kZoomAbsoluteControl, Control::Kind::kRange)) {
    return zoom->range;
  }
  // No zoom: a range of one level.
  return ControlRange{};
}

ErrorOr<double> CameraPlugin::GetMinZoomLevel(const int64_t texture_id) {
  if (!FindView(texture_id)) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(1.0);
}

ErrorOr<double> CameraPlugin::GetMaxZoomLevel(const int64_t texture_id) {
  uint32_t node = 0;
  const auto range = ZoomRange(texture_id, &node);
  if (!range) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(MaxZoomLevel(*range));
}

std::optional<FlutterError> CameraPlugin::SetZoomLevel(const int64_t texture_id,
                                                       const double zoom) {
  uint32_t node = 0;
  const auto range = ZoomRange(texture_id, &node);
  if (!range) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  const double max = MaxZoomLevel(*range);
  // A little over, as the level is a double the app may have worked out.
  if (!(zoom >= 1.0 - 1e-6 && zoom <= max + 1e-6)) {
    return FlutterError(
        "ZOOM_ERROR",
        fmt::format("Zoom level {} is not from 1 to {}.", zoom, max));
  }
  if (range->max <= range->min) {
    // No zoom, and none asked for.
    return std::nullopt;
  }
  const int32_t value = ZoomValue(*range, zoom);
  ihs::log::debug("[camera_plugin] zoom {} on node {}: {}", zoom, node, value);
  if (!pipewire_graph::instance().setNodeControl(node, kZoomAbsoluteControl,
                                                 value)) {
    return FlutterError("ZOOM_ERROR", "PipeWire did not take the zoom.");
  }
  return std::nullopt;
}

bool CameraPlugin::ExposureControls::offsets() const {
  return menu != nullptr && time != nullptr && ManualExposureMode(*menu);
}

CameraPlugin::ExposureControls CameraPlugin::FindExposureControls(
    const std::vector<Control>& controls) {
  ExposureControls found;
  found.menu =
      FindControl(controls, kAutoExposureControl, Control::Kind::kMenu);
  found.time = FindControl(controls, kExposureControl, Control::Kind::kRange);
  if (found.time == nullptr) {
    found.time =
        FindControl(controls, kExposureAbsoluteControl, Control::Kind::kRange);
  }
  return found;
}

void CameraPlugin::ResetControls(const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return;
  }
  exposure_.erase(node);
  auto& mgr = pipewire_graph::instance();
  if (const ExposureControls exposure = FindExposureControls(*controls);
      exposure.menu != nullptr) {
    if (const auto mode = AutoExposureMode(*exposure.menu)) {
      mgr.setNodeControl(node, kAutoExposureControl, *mode);
    }
  }
  if (FindControl(*controls, kAutoFocusControl, Control::Kind::kBool)) {
    mgr.setNodeControl(node, kAutoFocusControl, 1, Control::Kind::kBool);
  }
}

std::optional<FlutterError> CameraPlugin::SetExposureLocked(
    const int64_t texture_id,
    const bool locked) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  const ExposureControls exposure = FindExposureControls(*controls);
  const auto mode = exposure.menu == nullptr ? std::nullopt
                    : locked ? ManualExposureMode(*exposure.menu)
                             : AutoExposureMode(*exposure.menu);
  if (!mode) {
    if (!locked && exposure.menu == nullptr) {
      // A camera without the control chooses its exposure itself.
      return std::nullopt;
    }
    return FlutterError("EXPOSURE_ERROR",
                        locked ? "This camera's exposure cannot be locked."
                               : "This camera cannot choose its exposure.");
  }
  auto& mgr = pipewire_graph::instance();
  ExposureState& state = exposure_[node];
  if (!locked && state.locked && exposure.time != nullptr &&
      state.offset != 0.0) {
    // Back to the time it was locked at, which it may read when locked again.
    mgr.setNodeControl(node, exposure.time->id, state.base);
  }
  if (locked && exposure.time != nullptr) {
    // The time it has now, which a camera in auto exposure may give as the
    // one it chose.
    state.base = exposure.time->range.def;
    if (const auto values = mgr.getNodeValues(node)) {
      if (const auto it = values->find(exposure.time->id);
          it != values->end()) {
        state.base = it->second;
      }
    }
  }
  ihs::log::debug("[camera_plugin] exposure {} on node {}",
                  locked ? "locked" : "auto", node);
  if (!mgr.setNodeControl(node, kAutoExposureControl, *mode)) {
    return FlutterError("EXPOSURE_ERROR",
                        "PipeWire did not take the exposure mode.");
  }
  state.locked = locked;
  if (locked && exposure.time != nullptr && state.offset != 0.0) {
    mgr.setNodeControl(
        node, exposure.time->id,
        ExposureValue(exposure.time->range, state.base, state.offset));
  }
  return std::nullopt;
}

ErrorOr<double> CameraPlugin::GetMinExposureOffset(const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(
      FindExposureControls(*controls).offsets() ? -kMaxExposureOffset : 0.0);
}

ErrorOr<double> CameraPlugin::GetMaxExposureOffset(const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(
      FindExposureControls(*controls).offsets() ? kMaxExposureOffset : 0.0);
}

ErrorOr<double> CameraPlugin::GetExposureOffsetStepSize(
    const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(
      FindExposureControls(*controls).offsets() ? kExposureOffsetStep : 0.0);
}

ErrorOr<double> CameraPlugin::SetExposureOffset(const int64_t texture_id,
                                                const double offset) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  const ExposureControls exposure = FindExposureControls(*controls);
  const double most = exposure.offsets() ? kMaxExposureOffset : 0.0;
  // A little over, as the offset is a double the app may have worked out.
  if (!(std::abs(offset) <= most + 1e-6)) {
    return ErrorOr<double>(
        FlutterError("EXPOSURE_OFFSET_ERROR",
                     fmt::format("Exposure offset {} is not from {} to {}.",
                                 offset, -most, most)));
  }
  if (!exposure.offsets()) {
    return ErrorOr<double>(0.0);
  }
  const double rounded = RoundExposureOffset(offset);
  ExposureState& state = exposure_[node];
  if (!state.locked) {
    if (rounded != 0.0) {
      return ErrorOr<double>(
          FlutterError("EXPOSURE_OFFSET_ERROR",
                       "This camera takes an exposure offset only with its "
                       "exposure locked."));
    }
    state.offset = 0.0;
    return ErrorOr<double>(0.0);
  }
  const int32_t value =
      ExposureValue(exposure.time->range, state.base, rounded);
  ihs::log::debug("[camera_plugin] exposure offset {} on node {}: {}", rounded,
                  node, value);
  if (!pipewire_graph::instance().setNodeControl(node, exposure.time->id,
                                                 value)) {
    return ErrorOr<double>(FlutterError(
        "EXPOSURE_OFFSET_ERROR", "PipeWire did not take the exposure time."));
  }
  state.offset = rounded;
  return ErrorOr<double>(rounded);
}

std::optional<FlutterError> CameraPlugin::SetFocusLocked(
    const int64_t texture_id,
    const bool locked) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  const Control* focus =
      FindControl(*controls, kAutoFocusControl, Control::Kind::kBool);
  if (focus == nullptr) {
    // A fixed focus is as good as either.
    return std::nullopt;
  }
  ihs::log::debug("[camera_plugin] focus {} on node {}",
                  locked ? "locked" : "auto", node);
  if (!pipewire_graph::instance().setNodeControl(
          node, kAutoFocusControl, locked ? 0 : 1, Control::Kind::kBool)) {
    return FlutterError("FOCUS_ERROR", "PipeWire did not take the focus mode.");
  }
  return std::nullopt;
}

}  // namespace camera_plugin
