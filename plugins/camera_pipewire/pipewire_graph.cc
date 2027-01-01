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

#include "pipewire_graph.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>

#include <cstring>
#include <utility>

#include <pipewire/device.h>
#include <pipewire/node.h>
#include <spa/param/param.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>

#include "camera_offers.h"
#include "logging/logging.h"

pipewire_graph& pipewire_graph::instance() {
  static pipewire_graph s_instance;
  return s_instance;
}

pipewire_graph::pipewire_graph() = default;

pipewire_graph::~pipewire_graph() {
  // Ensure shutdown is called in case the user forgot
  if (initialized_) {
    shutdown();
  }
}

// Callback function for detecting cameras
void pipewire_graph::on_global(void* data,
                               const uint32_t id,
                               uint32_t /*permissions*/,
                               const char* type,
                               const uint32_t version,
                               const struct spa_dict* props) {
  if (!data) {
    ihs::log::error("on_global received null data");
    return;
  }

  if (!props)
    return;

  auto* self = static_cast<pipewire_graph*>(data);

  if (strcmp(type, PW_TYPE_INTERFACE_Node) == 0) {
    self->handleNodeInfo(id, version, props);
  } else if (strcmp(type, PW_TYPE_INTERFACE_Port) == 0) {
    self->handlePortInfo(id, version, props);
  } else if (strcmp(type, PW_TYPE_INTERFACE_Link) == 0) {
    self->handleLinkInfo(id, version, props);
  }
}
void pipewire_graph::on_global_remove(void* data, const uint32_t id) {
  if (!data) {
    ihs::log::error("[error] on_global_remove received null data");
    return;
  }
  auto* self = static_cast<pipewire_graph*>(data);
  std::lock_guard lock(self->data_mutex_);
  self->nodes_.erase(id);
  self->node_ports_.erase(id);
  self->links_.erase(id);
  // |id| may be a port's: ports are kept by their node's id.
  for (auto& [node_id, ports] : self->node_ports_) {
    ports.erase(
        std::remove_if(ports.begin(), ports.end(),
                       [id](const PortInfo& port) { return port.id == id; }),
        ports.end());
  }
  self->active_links_.erase(
      std::remove_if(self->active_links_.begin(), self->active_links_.end(),
                     [id](const LinkInfo& link) { return link.id == id; }),
      self->active_links_.end());

  // Rebuild filtered views efficiently
  self->camera_nodes_.erase(
      std::remove_if(self->camera_nodes_.begin(), self->camera_nodes_.end(),
                     [id](const NodeInfo& node) { return node.id == id; }),
      self->camera_nodes_.end());

  self->audio_nodes_.erase(
      std::remove_if(self->audio_nodes_.begin(), self->audio_nodes_.end(),
                     [id](const NodeInfo& node) { return node.id == id; }),
      self->audio_nodes_.end());

  self->all_nodes_.erase(
      std::remove_if(self->all_nodes_.begin(), self->all_nodes_.end(),
                     [id](const NodeInfo& node) { return node.id == id; }),
      self->all_nodes_.end());
}

void pipewire_graph::on_core_done(void* data,
                                  const uint32_t id,
                                  const int seq) {
  auto* self = static_cast<pipewire_graph*>(data);
  if (id != PW_ID_CORE) {
    return;
  }
  self->done_seq_ = seq;
  if (seq == self->first_list_seq_) {
    self->first_list_done_ = true;
  }
  pw_thread_loop_signal(self->pw_thread_loop_, false);
}

void pipewire_graph::on_core_error(void* data,
                                   const uint32_t id,
                                   const int /* seq */,
                                   const int res,
                                   const char* message) {
  // The others are about one object, whose owner is told.
  if (id != PW_ID_CORE || res != -EPIPE) {
    return;
  }
  auto* self = static_cast<pipewire_graph*>(data);
  ihs::log::error("[PipewireGraph] lost the PipeWire server: {}",
                  message != nullptr ? message : "(no message)");
  self->lost_ = true;
  // No list will come.
  pw_thread_loop_signal(self->pw_thread_loop_, false);
}

template <typename Done>
bool pipewire_graph::waitUntil(Done done) {
  timespec deadline{};
  pw_thread_loop_get_time(pw_thread_loop_, &deadline, kFirstListTimeoutNs);
  while (!done() && !lost_ &&
         pw_thread_loop_timed_wait_full(pw_thread_loop_, &deadline) >= 0) {
  }
  return done();
}

std::optional<std::vector<CameraOffer>> pipewire_graph::getCameraOffers(
    const uint32_t id) {
  const auto cameras = getCameraNodes();
  if (std::none_of(cameras.begin(), cameras.end(),
                   [id](const NodeInfo& node) { return node.id == id; })) {
    return std::nullopt;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || lost_) {
    return std::nullopt;
  }

  std::vector<CameraOffer> offers;
  pw_node_events events{};
  events.version = PW_VERSION_NODE_EVENTS;
  events.param = [](void* data, int /* seq */, const uint32_t param_id,
                    uint32_t /* index */, uint32_t /* next */,
                    const spa_pod* param) {
    if (param_id == SPA_PARAM_EnumFormat) {
      AddCameraOffers(param, *static_cast<std::vector<CameraOffer>*>(data));
    }
  };

  pw_thread_loop_lock(pw_thread_loop_);
  bool done = false;
  if (auto* node = static_cast<pw_node*>(pw_registry_bind(
          pw_registry_, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0))) {
    spa_hook listener{};
    pw_node_add_listener(node, &listener, &events, &offers);
    pw_node_enum_params(node, 0, SPA_PARAM_EnumFormat, 0, UINT32_MAX, nullptr);
    // Answered after the formats.
    const int seq = pw_core_sync(pw_core_, PW_ID_CORE, 0);
    done = waitUntil([this, seq] { return done_seq_ == seq; });
    spa_hook_remove(&listener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node));
  }
  pw_thread_loop_unlock(pw_thread_loop_);
  if (!done) {
    return std::nullopt;
  }
  return offers;
}

std::optional<std::map<std::string, std::string>>
pipewire_graph::getDeviceProperties(const uint32_t id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || lost_) {
    return std::nullopt;
  }

  std::map<std::string, std::string> properties;
  pw_device_events events{};
  events.version = PW_VERSION_DEVICE_EVENTS;
  events.info = [](void* data, const pw_device_info* info) {
    if (info == nullptr || info->props == nullptr) {
      return;
    }
    auto& out = *static_cast<std::map<std::string, std::string>*>(data);
    const spa_dict_item* item = nullptr;
    spa_dict_for_each(item, info->props) {
      if (item->key != nullptr && item->value != nullptr) {
        out[item->key] = item->value;
      }
    }
  };

  pw_thread_loop_lock(pw_thread_loop_);
  bool done = false;
  if (auto* device = static_cast<pw_device*>(pw_registry_bind(
          pw_registry_, id, PW_TYPE_INTERFACE_Device, PW_VERSION_DEVICE, 0))) {
    spa_hook listener{};
    pw_device_add_listener(device, &listener, &events, &properties);
    // The info comes when bound, before this is answered.
    const int seq = pw_core_sync(pw_core_, PW_ID_CORE, 0);
    done = waitUntil([this, seq] { return done_seq_ == seq; });
    spa_hook_remove(&listener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(device));
  }
  pw_thread_loop_unlock(pw_thread_loop_);
  if (!done) {
    return std::nullopt;
  }
  return properties;
}

bool pipewire_graph::enumNodeParams(
    const uint32_t id,
    const uint32_t param_id,
    const std::function<void(const spa_pod*)>& each) {
  struct Want {
    uint32_t param_id;
    const std::function<void(const spa_pod*)>* each;
  } want{param_id, &each};
  pw_node_events events{};
  events.version = PW_VERSION_NODE_EVENTS;
  events.param = [](void* data, int /* seq */, const uint32_t got,
                    uint32_t /* index */, uint32_t /* next */,
                    const spa_pod* param) {
    const auto* w = static_cast<const Want*>(data);
    if (got == w->param_id) {
      (*w->each)(param);
    }
  };

  pw_thread_loop_lock(pw_thread_loop_);
  bool done = false;
  if (auto* node = static_cast<pw_node*>(pw_registry_bind(
          pw_registry_, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0))) {
    spa_hook listener{};
    pw_node_add_listener(node, &listener, &events, &want);
    pw_node_enum_params(node, 0, param_id, 0, UINT32_MAX, nullptr);
    const int seq = pw_core_sync(pw_core_, PW_ID_CORE, 0);
    done = waitUntil([this, seq] { return done_seq_ == seq; });
    spa_hook_remove(&listener);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node));
  }
  pw_thread_loop_unlock(pw_thread_loop_);
  return done;
}

std::optional<std::vector<camera_plugin::Control>>
pipewire_graph::getNodeControls(const uint32_t id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || lost_) {
    return std::nullopt;
  }
  std::vector<camera_plugin::Control> controls;
  if (!enumNodeParams(id, SPA_PARAM_PropInfo, [&](const spa_pod* param) {
        if (auto control = camera_plugin::ReadControl(param)) {
          controls.push_back(std::move(*control));
        }
      })) {
    return std::nullopt;
  }
  return controls;
}

std::optional<std::map<uint32_t, int32_t>> pipewire_graph::getNodeValues(
    const uint32_t id) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || lost_) {
    return std::nullopt;
  }
  std::map<uint32_t, int32_t> values;
  if (!enumNodeParams(id, SPA_PARAM_Props, [&](const spa_pod* param) {
        values.merge(camera_plugin::ReadControlValues(param));
      })) {
    return std::nullopt;
  }
  return values;
}

bool pipewire_graph::setNodeControl(const uint32_t id,
                                    const uint32_t key,
                                    const int32_t value,
                                    const camera_plugin::Control::Kind kind) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_ || lost_) {
    return false;
  }
  std::array<uint8_t, 128> buffer{};
  spa_pod_builder builder{};
  spa_pod_builder_init(&builder, buffer.data(),
                       static_cast<uint32_t>(buffer.size()));
  spa_pod_frame frame{};
  spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Props,
                              SPA_PARAM_Props);
  spa_pod_builder_prop(&builder, key, 0);
  if (kind == camera_plugin::Control::Kind::kBool) {
    spa_pod_builder_bool(&builder, value != 0);
  } else {
    spa_pod_builder_int(&builder, value);
  }
  const auto* props =
      static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &frame));

  pw_thread_loop_lock(pw_thread_loop_);
  bool done = false;
  int result = -1;
  if (auto* node = static_cast<pw_node*>(pw_registry_bind(
          pw_registry_, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0))) {
    result = pw_node_set_param(node, SPA_PARAM_Props, 0, props);
    // Answered once the server has had it.
    const int seq = pw_core_sync(pw_core_, PW_ID_CORE, 0);
    done = waitUntil([this, seq] { return done_seq_ == seq; });
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(node));
  }
  pw_thread_loop_unlock(pw_thread_loop_);
  return done && result >= 0;
}

bool pipewire_graph::waitForFirstList() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!initialized_) {
    return false;
  }
  pw_thread_loop_lock(pw_thread_loop_);
  const bool done = waitUntil([this] { return first_list_done_; });
  pw_thread_loop_unlock(pw_thread_loop_);
  return done;
}

bool pipewire_graph::initialize() {
  std::lock_guard<std::mutex> lock(mutex_);

  if (initialized_) {
    // Already initialized
    return true;
  }

  // 1) Initialize PipeWire library (safe to call once)
  pw_init(nullptr, nullptr);

  // 2) Create the main loop, context, and core
  pw_thread_loop_ = pw_thread_loop_new("camera-loop", nullptr);
  if (!pw_thread_loop_) {
    ihs::log::error("[CameraManager] failed to create pw_main_loop.");
    return false;
  }

  // 3) Start the loop in its own thread
  if (int ret = pw_thread_loop_start(pw_thread_loop_); ret != 0) {
    ihs::log::error("[CameraManager] failed to start pw_thread_loop (err={})",
                    ret);
    pw_thread_loop_destroy(pw_thread_loop_);
    pw_thread_loop_ = nullptr;
    return false;
  }

  // 4) Lock the loop for context/core creation
  pw_thread_loop_lock(pw_thread_loop_);
  {
    // We get the underlying spa_loop from the thread loop
    if (auto* loop = pw_thread_loop_get_loop(pw_thread_loop_); !loop) {
      ihs::log::error("[CameraManager] could not get loop from threadLoop.");
    } else {
      // Create PipeWire context
      pw_context_ = pw_context_new(loop, nullptr, 0);
      if (!pw_context_) {
        ihs::log::error("[CameraManager] failed to create pw_context.");
      } else {
        // Connect to PipeWire core
        pw_core_ = pw_context_connect(pw_context_, nullptr, 0);
        if (!pw_core_) {
          ihs::log::error(
              "[CameraManager] could not connect to PipeWire core.");
        } else {
          pw_registry_ = pw_core_get_registry(pw_core_, PW_VERSION_REGISTRY, 0);
          static pw_registry_events registry_events = {
              .version = PW_VERSION_REGISTRY_EVENTS,
              .global = on_global,
              .global_remove = on_global_remove,
          };
          pw_registry_add_listener(pw_registry_, &registry_listener_,
                                   &registry_events, this);
          // The server answers this once it has sent what it has now.
          static pw_core_events core_events = {
              .version = PW_VERSION_CORE_EVENTS,
              .info = nullptr,
              .done = on_core_done,
              .ping = nullptr,
              .error = on_core_error,
              .remove_id = nullptr,
              .bound_id = nullptr,
              .add_mem = nullptr,
              .remove_mem = nullptr,
              .bound_props = nullptr,
          };
          first_list_done_ = false;
          done_seq_.reset();
          lost_ = false;
          pw_core_add_listener(pw_core_, &core_listener_, &core_events, this);
          first_list_seq_ = pw_core_sync(pw_core_, PW_ID_CORE, 0);
        }
      }
    }
  }
  pw_thread_loop_unlock(pw_thread_loop_);

  // Check we have context & core
  if (!pw_context_ || !pw_core_) {
    // Something failed, such as no PipeWire server running.
    pw_thread_loop_stop(pw_thread_loop_);
    if (pw_context_) {
      pw_context_destroy(pw_context_);
      pw_context_ = nullptr;
    }
    pw_thread_loop_destroy(pw_thread_loop_);
    pw_thread_loop_ = nullptr;
    pw_deinit();
    return false;
  }

  initialized_ = true;
  return true;
}

void pipewire_graph::shutdown() {
  std::lock_guard<std::mutex> lock(mutex_);

  if (!initialized_) {
    return;
  }

  // 1) Stop the background thread loop
  pw_thread_loop_stop(pw_thread_loop_);

  // 2) Lock while destroying
  pw_thread_loop_lock(pw_thread_loop_);
  {
    // Before what they listen to is gone.
    spa_hook_remove(&registry_listener_);
    spa_hook_remove(&core_listener_);
    pw_proxy_destroy(reinterpret_cast<pw_proxy*>(pw_registry_));
    pw_registry_ = nullptr;
    if (pw_core_) {
      pw_core_disconnect(pw_core_);
      pw_core_ = nullptr;
    }
    if (pw_context_) {
      pw_context_destroy(pw_context_);
      pw_context_ = nullptr;
    }
  }
  pw_thread_loop_unlock(pw_thread_loop_);

  // 3) Destroy the thread loop
  pw_thread_loop_destroy(pw_thread_loop_);
  pw_thread_loop_ = nullptr;

  // 4) De-init PipeWire
  pw_deinit();
  lost_ = false;
  {
    // A new connection lists them again.
    std::lock_guard data_lock(data_mutex_);
    nodes_.clear();
    node_ports_.clear();
    links_.clear();
    camera_nodes_.clear();
    audio_nodes_.clear();
    all_nodes_.clear();
    active_links_.clear();
  }
  initialized_ = false;
  ihs::log::info("[PipewireGraph] Shutdown completed");
}

void pipewire_graph::handleNodeInfo(const uint32_t id,
                                    const uint32_t version,
                                    const spa_dict* props) {
  std::lock_guard lock(data_mutex_);

  NodeInfo node{};
  node.id = id;
  node.version = version;
  node.name = getStringProperty(props, PW_KEY_NODE_NAME);
  node.description = getStringProperty(props, PW_KEY_NODE_DESCRIPTION);
  node.device_id = getIdProperty(props, PW_KEY_DEVICE_ID);
  node.media_class = getStringProperty(props, PW_KEY_MEDIA_CLASS);
  node.factory_name = getStringProperty(props, PW_KEY_FACTORY_NAME);
  node.is_camera = isCamera(props);
  node.is_audio = isAudio(props);

  nodes_[id] = node;
  all_nodes_.push_back(node);

  if (node.is_camera) {
    camera_nodes_.push_back(node);
  }
  if (node.is_audio) {
    audio_nodes_.push_back(node);
  }

  printDebugNodeInfo(node);
}

void pipewire_graph::handlePortInfo(const uint32_t id,
                                    uint32_t /* version */,
                                    const spa_dict* props) {
  std::lock_guard lock(data_mutex_);

  PortInfo port{};
  port.id = id;
  port.name = getStringProperty(props, PW_KEY_PORT_NAME);
  port.direction = getStringProperty(props, PW_KEY_PORT_DIRECTION);
  port.format = getStringProperty(props, PW_KEY_FORMAT_DSP);

  if (const auto node_id = getIdProperty(props, PW_KEY_NODE_ID)) {
    port.node_id = *node_id;
    node_ports_[port.node_id].push_back(port);
  }

  printDebugPortInfo(port);
}

void pipewire_graph::handleLinkInfo(const uint32_t id,
                                    uint32_t /* version */,
                                    const spa_dict* props) {
  std::lock_guard lock(data_mutex_);

  LinkInfo link{};
  link.id = id;

  link.output_node_id =
      getIdProperty(props, PW_KEY_LINK_OUTPUT_NODE).value_or(0);
  link.input_node_id = getIdProperty(props, PW_KEY_LINK_INPUT_NODE).value_or(0);
  link.output_port_id =
      getIdProperty(props, PW_KEY_LINK_OUTPUT_PORT).value_or(0);
  link.input_port_id = getIdProperty(props, PW_KEY_LINK_INPUT_PORT).value_or(0);

  links_[id] = link;
  active_links_.push_back(link);

  printDebugLinkInfo(link);
}

bool pipewire_graph::isCamera(const spa_dict* props) {
  const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
  return media_class &&
         (strstr(media_class, "Video/Source") || strstr(media_class, "Camera"));
}

bool pipewire_graph::isAudio(const spa_dict* props) {
  const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
  return media_class && (strstr(media_class, "Audio/Source") ||
                         strstr(media_class, "Audio/Sink"));
}

std::string pipewire_graph::getStringProperty(const spa_dict* props,
                                              const char* key) {
  const char* value = spa_dict_lookup(props, key);
  return value ? std::string(value) : std::string();
}

std::optional<uint32_t> pipewire_graph::getIdProperty(const spa_dict* props,
                                                      const char* key) {
  const char* value = spa_dict_lookup(props, key);
  if (value == nullptr) {
    return std::nullopt;
  }
  const char* end = value + std::strlen(value);
  uint32_t id = 0;
  const auto [ptr, ec] = std::from_chars(value, end, id);
  if (ec != std::errc() || ptr != end) {
    return std::nullopt;
  }
  return id;
}

std::vector<NodeInfo> pipewire_graph::getCameraNodes() const {
  std::lock_guard lock(data_mutex_);
  return camera_nodes_;
}

std::vector<NodeInfo> pipewire_graph::getAudioNodes() const {
  std::lock_guard lock(data_mutex_);
  return audio_nodes_;
}

std::vector<NodeInfo> pipewire_graph::getAllNodes() const {
  std::lock_guard lock(data_mutex_);
  return all_nodes_;
}

std::optional<NodeInfo> pipewire_graph::getNodeById(const uint32_t id) const {
  std::lock_guard lock(data_mutex_);
  const auto it = nodes_.find(id);
  if (it == nodes_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::vector<PortInfo> pipewire_graph::getPortsForNode(
    const uint32_t node_id) const {
  std::lock_guard lock(data_mutex_);
  const auto it = node_ports_.find(node_id);
  if (it == node_ports_.end()) {
    return {};
  }
  return it->second;
}

std::vector<LinkInfo> pipewire_graph::getActiveLinks() const {
  std::lock_guard lock(data_mutex_);
  return active_links_;
}

size_t pipewire_graph::getNodeCount() const {
  std::lock_guard lock(data_mutex_);
  return nodes_.size();
}

size_t pipewire_graph::getCameraCount() const {
  std::lock_guard lock(data_mutex_);
  return camera_nodes_.size();
}

size_t pipewire_graph::getAudioCount() const {
  std::lock_guard lock(data_mutex_);
  return audio_nodes_.size();
}

void pipewire_graph::printDebugNodeInfo(const NodeInfo& node) {
  ihs::log::debug(
      "[PipewireGraph] Node ID: {} | Name: {} | Media Class: {} | Factory: {} "
      "| Version: {} | Camera: {} | Audio: {}",
      node.id, node.name, node.media_class, node.factory_name, node.version,
      node.is_camera, node.is_audio);
}

void pipewire_graph::printDebugPortInfo(const PortInfo& port) {
  ihs::log::debug(
      "[PipewireGraph] Port ID: {} | Node ID: {} | Name: {} | Direction: {} | "
      "Format: {}",
      port.id, port.node_id, port.name, port.direction, port.format);
}

void pipewire_graph::printDebugLinkInfo(const LinkInfo& link) {
  ihs::log::debug(
      "[PipewireGraph] Link ID: {} | Output Node: {} | Input Node: {} | Output "
      "Port: {} | Input Port: {}",
      link.id, link.output_node_id, link.input_node_id, link.output_port_id,
      link.input_port_id);
}