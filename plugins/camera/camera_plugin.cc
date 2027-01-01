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

#include "camera_plugin.h"

#include <utility>

#include "camera/camera_names.h"
#ifdef CAMERA_ALSA
#include "alsa_sound.h"
#endif
#include "libcamera_view.h"

namespace camera_plugin {

// static
void CameraPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarDesktop* registrar) {
  auto plugin = std::make_unique<CameraPlugin>(registrar);
  SetUp(registrar->messenger(), plugin.get());
  registrar->AddPlugin(std::move(plugin));
}

CameraPlugin::CameraPlugin(flutter::PluginRegistrarDesktop* registrar)
    : CameraHost(registrar) {}

CameraPlugin::~CameraPlugin() {
  // The views let go of their cameras before libcamera stops.
  Close();
}

std::vector<CameraHost::Camera> CameraPlugin::ListCameras() {
  std::vector<Camera> list;
  if (!Connect()) {
    return list;
  }
  const std::vector<LibcameraInfo> infos = cameras_.List();
  std::vector<CameraNode> nodes;
  nodes.reserve(infos.size());
  for (size_t i = 0; i < infos.size(); ++i) {
    nodes.push_back({static_cast<uint32_t>(i), infos[i].id, infos[i].model});
  }
  for (const NamedCamera& named : NameCameras(nodes)) {
    const LibcameraInfo& info = infos[named.id];
    list.push_back({info.id, named.name,
                    PlaceCamera(info.location, std::to_string(info.rotation))});
  }
  return list;
}

std::optional<CameraHost::Camera> CameraPlugin::FindCameraNamed(
    const std::string& name) {
  for (Camera& camera : ListCameras()) {
    // libcamera's own id will do as well.
    if (camera.name == name || camera.id == name) {
      return std::move(camera);
    }
  }
  return std::nullopt;
}

std::optional<std::vector<CameraOffer>> CameraPlugin::Offers(
    const std::string& id) {
  const auto camera = cameras_.Get(id);
  if (!camera) {
    return std::nullopt;
  }
  return LibcameraList::Offers(*camera);
}

std::shared_ptr<CameraView> CameraPlugin::MakeView(const std::string& id,
                                                   const CameraMode& mode) {
  auto camera = cameras_.Get(id);
  const CameraMode fitted =
      camera ? LibcameraView::FitMode(*camera, mode) : mode;
  return std::make_shared<LibcameraView>(registrar()->texture_registrar(),
                                         std::move(camera), id, fitted);
}

CameraControls* CameraPlugin::Controls(const CameraView& view) {
  const auto* shown = dynamic_cast<const LibcameraView*>(&view);
  return shown != nullptr ? shown->controls() : nullptr;
}

std::unique_ptr<SoundSource> CameraPlugin::MakeSound() {
#ifdef CAMERA_ALSA
  return std::make_unique<AlsaSound>();
#else
  return nullptr;
#endif
}

}  // namespace camera_plugin
