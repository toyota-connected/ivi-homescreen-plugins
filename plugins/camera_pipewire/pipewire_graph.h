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

#ifndef PLUGINS_CAMERA_PIPEWIRE_PIPEWIREGRAPH_H
#define PLUGINS_CAMERA_PIPEWIRE_PIPEWIREGRAPH_H

#include <pipewire/core.h>
#include <pipewire/pipewire.h>
#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "camera/camera_modes.h"
#include "camera_controls.h"

struct NodeInfo {
  uint32_t id;
  std::string name;
  std::string description;
  // The PipeWire device it comes from, if any.
  std::optional<uint32_t> device_id;
  std::string media_class;
  std::string factory_name;
  uint32_t version;
  bool is_camera;
  bool is_audio;
};

struct PortInfo {
  uint32_t id;
  uint32_t node_id;
  std::string name;
  std::string direction;  // "Input" or "Output"
  std::string format;
};

struct LinkInfo {
  uint32_t id;
  uint32_t output_node_id;
  uint32_t input_node_id;
  uint32_t output_port_id;
  uint32_t input_port_id;
};

class pipewire_graph {
 public:
  ~pipewire_graph();
  pipewire_graph();
  static pipewire_graph& instance();
  pw_thread_loop* threadLoop() const { return pw_thread_loop_; }
  pw_core* core() const { return pw_core_; }

  // Initialize and start object discovery.  False without a PipeWire server;
  // calling it again tries again.
  bool initialize();
  // Waits until what the server had at initialize() is known.  That takes
  // milliseconds; a server that does not answer is given up on.
  bool waitForFirstList();
  // What the camera with this node id offers.  Asks it, which does not start
  // it, and waits like waitForFirstList().  Empty without an answer, or if
  // there is no such camera.
  std::optional<std::vector<CameraOffer>> getCameraOffers(uint32_t id);
  // All the properties of the device with this id, which the registry gives
  // only some of.  Asks for and waits like getCameraOffers().  Empty without
  // an answer.
  std::optional<std::map<std::string, std::string>> getDeviceProperties(
      uint32_t id);
  // The controls of the node with this id.  Asks for and waits like
  // getCameraOffers().  Empty without an answer.
  std::optional<std::vector<camera_plugin::Control>> getNodeControls(
      uint32_t id);
  // The node's integer and bool control values now, by key.  Empty without an
  // answer.
  std::optional<std::map<uint32_t, int32_t>> getNodeValues(uint32_t id);
  // Sets the control |key| of the node with this id to |value|, sent as a
  // bool for a bool control, and waits until the server has had it.  False
  // without an answer.  A value the camera refuses is only logged by the
  // server.
  bool setNodeControl(
      uint32_t id,
      uint32_t key,
      int32_t value,
      camera_plugin::Control::Kind kind = camera_plugin::Control::Kind::kRange);
  // Whether the server has gone since initialize().  To connect again, stop
  // what uses the connection, then shutdown() and initialize().
  [[nodiscard]] bool lost() const { return lost_; }
  void shutdown();

  // Copies, as PipeWire's thread changes the lists.
  std::vector<NodeInfo> getCameraNodes() const;
  std::vector<NodeInfo> getAudioNodes() const;
  std::vector<NodeInfo> getAllNodes() const;

  std::optional<NodeInfo> getNodeById(uint32_t id) const;
  std::vector<PortInfo> getPortsForNode(uint32_t node_id) const;
  std::vector<LinkInfo> getActiveLinks() const;

  // Statistics
  size_t getNodeCount() const;
  size_t getCameraCount() const;
  size_t getAudioCount() const;

  // The id in |key|, if it holds one.  Does not throw: it runs on PipeWire's
  // thread, where an exception would end the process.
  static std::optional<uint32_t> getIdProperty(const spa_dict* props,
                                               const char* key);

 private:
  // Registry event handlers
  static void on_global(void* data,
                        uint32_t id,
                        uint32_t permissions,
                        const char* type,
                        uint32_t version,
                        const struct spa_dict* props);

  static void on_global_remove(void* data, uint32_t id);
  static void on_core_done(void* data, uint32_t id, int seq);
  static void on_core_error(void* data,
                            uint32_t id,
                            int seq,
                            int res,
                            const char* message);
  // Object-specific handlers
  void handleNodeInfo(uint32_t id, uint32_t version, const spa_dict* props);
  void handlePortInfo(uint32_t id, uint32_t version, const spa_dict* props);
  void handleLinkInfo(uint32_t id, uint32_t version, const spa_dict* props);

  // Helper methods
  static bool isCamera(const spa_dict* props);
  static bool isAudio(const spa_dict* props);
  static std::string getStringProperty(const spa_dict* props, const char* key);

  // PipeWire objects (not owned)
  pw_thread_loop* pw_thread_loop_ = nullptr;
  pw_context* pw_context_ = nullptr;
  pw_core* pw_core_ = nullptr;
  pw_registry* pw_registry_ = nullptr;

  // Registry listener
  spa_hook registry_listener_{};
  static const pw_registry_events registry_events_;

  static constexpr int64_t kFirstListTimeoutNs = SPA_NSEC_PER_SEC;
  // Under the thread loop's lock.
  spa_hook core_listener_{};
  // The last sync the server was asked for and the last it has answered, which
  // it does in order.
  int first_list_seq_ = 0;
  bool first_list_done_ = false;
  std::optional<int> done_seq_;
  // Waits, with the loop locked, until |done| or the time is up.
  template <typename Done>
  bool waitUntil(Done done);
  // Asks the node with this id for its |param_id| params, gives each to
  // |each| and waits for the last.  False without an answer.  Called with
  // |mutex_| held.
  bool enumNodeParams(uint32_t id,
                      uint32_t param_id,
                      const std::function<void(const spa_pod*)>& each);
  std::atomic<bool> lost_{false};

  // Optimized storage - separate containers for fast filtered access
  mutable std::mutex data_mutex_;
  mutable std::mutex mutex_;

  // Primary storage - indexed by ID for O(1) lookup
  std::unordered_map<uint32_t, NodeInfo> nodes_;
  std::unordered_map<uint32_t, std::vector<PortInfo>> node_ports_;
  std::unordered_map<uint32_t, LinkInfo> links_;

  // Filtered views for fast iteration.  All of these are under data_mutex_.
  std::vector<NodeInfo> camera_nodes_;
  std::vector<NodeInfo> audio_nodes_;
  std::vector<NodeInfo> all_nodes_;
  std::vector<LinkInfo> active_links_;

  bool initialized_ = false;

  // Debug/logging methods
  static void printDebugNodeInfo(const NodeInfo& node);
  static void printDebugPortInfo(const PortInfo& port);
  static void printDebugLinkInfo(const LinkInfo& link);
};

#endif  // PLUGINS_CAMERA_PIPEWIRE_PIPEWIREGRAPH_H
