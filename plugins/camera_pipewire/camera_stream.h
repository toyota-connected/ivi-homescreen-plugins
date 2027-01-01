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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERASTREAM_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERASTREAM_H

#include <cstdint>
#include <string>

#include <flutter/plugin_registrar_homescreen.h>
#include <pipewire/pipewire.h>

#include "camera/camera_modes.h"
#include "camera/camera_view.h"

/**
 * A single PipeWire camera stream, shown by CameraView.
 */
class camera_stream : public camera_plugin::CameraView {
 public:
  /**
   * Create a new CameraStream.
   * @param plugin_registrar  A Flutter TextureRegistrar used to create and
   * update a Flutter texture.
   * @param camera_id The id of the camera
   * @param mode      What to ask the camera for.
   */
  camera_stream(flutter::PluginRegistrarDesktop* plugin_registrar,
                std::string camera_id,
                const CameraMode& mode);

  /**
   * Destructor. Automatically stops the camera stream if running.
   */
  ~camera_stream() override;

  /**
   * Start capturing from the given PipeWire node ID (camera).
   * @param camera_id  The PipeWire node ID to capture from (e.g. "42").
   * @return true if successful, false otherwise.
   */
  bool Start(const std::string& camera_id);

  /**
   * Stop capturing if the stream is running.
   */
  void Stop();

  void PauseStream() const;
  void ResumeStream() const;
  [[nodiscard]] std::string camera_id() const { return camera_id_; }

 private:
  pw_stream* pw_stream_ = nullptr;

  // The listener hook must stay in scope; never store it on the stack.
  spa_hook stream_listener_{};

  void HandleProcess();
  // When PipeWire had the picture being handled, in CLOCK_MONOTONIC's
  // nanoseconds.
  int64_t FrameTime();
  int64_t cycle_time_{};

  // Camera name
  std::string camera_id_;
  // PipeWire callbacks (static => dispatch to instance)
  static void OnStreamStateChanged(void* data,
                                   pw_stream_state old_state,
                                   pw_stream_state new_state,
                                   const char* error);
  static void OnStreamParamChanged(void* data,
                                   uint32_t id,
                                   const spa_pod* param);
  static void OnStreamProcess(void* data);
  static void OnStartTimeout(void* data, uint64_t expirations);

  static constexpr int kStartTimeoutSeconds = 10;
  spa_source* start_timer_ = nullptr;
  // The type of the last frame's memory, logged when it changes.  PipeWire's
  // thread only.
  uint32_t data_type_{SPA_ID_INVALID};
};

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERASTREAM_H
