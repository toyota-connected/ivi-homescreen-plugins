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
#include <string_view>
#include <utility>

#include "camera/camera_names.h"
#include "camera_stream.h"
#include "logging/logging.h"
#include "node_controls.h"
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

CameraControls* CameraPlugin::Controls(const CameraView& view) {
  const std::string id = view.camera_id();
  uint32_t node = 0;
  if (const auto [ptr, ec] =
          std::from_chars(id.data(), id.data() + id.size(), node);
      ec != std::errc() || ptr != id.data() + id.size() || !Connect()) {
    return nullptr;
  }
  auto& controls = controls_[node];
  if (!controls) {
    controls =
        std::make_unique<DeviceControls>(std::make_unique<NodeControls>(node));
  }
  return controls.get();
}

}  // namespace camera_plugin
