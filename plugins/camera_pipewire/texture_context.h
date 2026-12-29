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

#ifndef PLUGINS_CAMERA_PIPEWIRE_TEXTURE_CONTEXT_H
#define PLUGINS_CAMERA_PIPEWIRE_TEXTURE_CONTEXT_H

#include <mutex>

#include <flutter/texture_registrar.h>

namespace camera_plugin {

// The shell's texture context, made current for as long as this lives.  EGL
// lets a context be current on one thread at a time, and the shell does not
// check, so the plugin's threads take it one after the other: the platform
// thread when it makes or gives back a texture, PipeWire's when it draws.
class TextureContext {
 public:
  explicit TextureContext(flutter::TextureRegistrar* textures);
  ~TextureContext();

  TextureContext(const TextureContext&) = delete;
  TextureContext& operator=(const TextureContext&) = delete;

  // False when the shell gave no context, as it does once it shuts down.
  [[nodiscard]] bool current() const { return current_; }

 private:
  std::unique_lock<std::mutex> lock_;
  flutter::TextureRegistrar* textures_;
  bool current_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_TEXTURE_CONTEXT_H
