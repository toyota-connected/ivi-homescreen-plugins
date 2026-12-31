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

#ifndef PLUGINS_COMMON_CAMERA_FLASH_LED_H_
#define PLUGINS_COMMON_CAMERA_FLASH_LED_H_

#include <filesystem>
#include <optional>

namespace plugin_common_camera {

// A camera flash LED in /sys/class/leds, lit through its brightness: on a
// flash LED that is its torch.
class FlashLed {
 public:
  // The LED CAMERA_FLASH_LED names in |leds|, none if it is "none", else the
  // first there named "*:flash".  Empty if there is none or it cannot be
  // written.
  static std::optional<FlashLed> Find(
      const std::filesystem::path& leds = "/sys/class/leds");

  // Lights it, at its most, or puts it out.  False if that failed.
  bool Set(bool on) const;

  [[nodiscard]] const std::filesystem::path& path() const { return path_; }

 private:
  FlashLed(std::filesystem::path path, int max);
  std::filesystem::path path_;
  int max_;
};

}  // namespace plugin_common_camera

#endif  // PLUGINS_COMMON_CAMERA_FLASH_LED_H_
