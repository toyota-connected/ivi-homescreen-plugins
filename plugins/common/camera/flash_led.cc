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

#include "flash_led.h"

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

namespace plugin_common_camera {

namespace {

constexpr char kFlashSuffix[] = ":flash";

std::optional<int> ReadInt(const std::filesystem::path& file) {
  std::ifstream in(file);
  int value = 0;
  if (in >> value) {
    return value;
  }
  return std::nullopt;
}

}  // namespace

FlashLed::FlashLed(std::filesystem::path path, const int max)
    : path_(std::move(path)), max_(max) {}

std::optional<FlashLed> FlashLed::Find(const std::filesystem::path& leds) {
  std::filesystem::path chosen;
  if (const char* name = std::getenv("CAMERA_FLASH_LED");
      name != nullptr && *name != '\0') {
    if (std::string(name) == "none") {
      return std::nullopt;
    }
    chosen = leds / name;
  } else {
    std::error_code error;
    std::vector<std::filesystem::path> found;
    for (const auto& entry : std::filesystem::directory_iterator(leds, error)) {
      const std::string name = entry.path().filename().string();
      if (name.size() > sizeof(kFlashSuffix) - 1 &&
          name.compare(name.size() - (sizeof(kFlashSuffix) - 1),
                       std::string::npos, kFlashSuffix) == 0) {
        found.push_back(entry.path());
      }
    }
    if (found.empty()) {
      return std::nullopt;
    }
    // The same one each time.
    chosen = *std::min_element(found.begin(), found.end());
  }
  const auto max = ReadInt(chosen / "max_brightness");
  if (!max || *max <= 0 || access((chosen / "brightness").c_str(), W_OK) != 0) {
    return std::nullopt;
  }
  return FlashLed(chosen, *max);
}

bool FlashLed::Set(const bool on) const {
  std::ofstream out(path_ / "brightness");
  out << (on ? max_ : 0) << '\n';
  out.flush();
  return static_cast<bool>(out);
}

}  // namespace plugin_common_camera
