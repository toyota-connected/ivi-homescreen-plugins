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

#include "pipewire_sound.h"

#include <cstdlib>
#include <string>
#include <utility>

#include "logging/logging.h"
#include "pipewire_graph.h"

namespace camera_plugin {

bool PipewireSound::Start(OnSound on_sound) {
  auto& graph = pipewire_graph::instance();
  if (!graph.initialize()) {
    return false;
  }
  const char* wanted = std::getenv("CAMERA_SOUND_SOURCE");
  const std::string source = wanted != nullptr ? wanted : "";
  bool sink = false;
  bool found = false;
  for (const NodeInfo& node : graph.getAudioNodes()) {
    const bool is_sink = node.media_class == "Audio/Sink";
    if (source.empty() ? !is_sink : node.name == source) {
      found = true;
      sink = is_sink;
      break;
    }
  }
  if (!found) {
    if (source.empty()) {
      ihs::log::warn("[PipewireSound] PipeWire has no source of sound");
      return false;
    }
    // It may be a serial number, or of a class that is not listed.
    ihs::log::debug("[PipewireSound] no sound node is named {}", source);
  }
  return capture_.Start(source, sink, std::move(on_sound));
}

}  // namespace camera_plugin
