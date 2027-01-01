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

#include "device_controls.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace camera_plugin {

namespace {

// The levels across a range whose least is not above 0.
constexpr double kUnscaledMaxLevel = 4.0;

bool HasMode(const Control& menu, const int32_t mode) {
  return std::find(menu.menu.begin(), menu.menu.end(), mode) != menu.menu.end();
}

struct ExposureControls {
  const Control* menu{};
  const Control* time{};
  // Whether it can be locked and offset.
  [[nodiscard]] bool offsets() const {
    return menu != nullptr && time != nullptr &&
           ManualExposureMode(*menu).has_value();
  }
};

ExposureControls FindExposure(const std::vector<Control>& controls) {
  return {FindControl(controls, kAutoExposure, Control::Kind::kMenu),
          FindControl(controls, kExposureAbsolute, Control::Kind::kRange)};
}

}  // namespace

const Control* FindControl(const std::vector<Control>& controls,
                           const uint32_t id,
                           const Control::Kind kind) {
  for (const Control& control : controls) {
    if (control.id == id && control.kind == kind) {
      return &control;
    }
  }
  return nullptr;
}

double MaxZoomLevel(const ControlRange& range) {
  if (range.max <= range.min) {
    return 1.0;
  }
  if (range.min > 0) {
    return static_cast<double>(range.max) / range.min;
  }
  return kUnscaledMaxLevel;
}

int32_t ZoomValue(const ControlRange& range, const double level) {
  if (range.max <= range.min) {
    return range.min;
  }
  double value = 0;
  if (range.min > 0) {
    value = level * range.min;
  } else {
    value = range.min + (level - 1.0) / (kUnscaledMaxLevel - 1.0) *
                            (static_cast<double>(range.max) - range.min);
  }
  // To the nearest step from the least.
  const double steps = std::round((value - range.min) / range.step);
  const double snapped = range.min + steps * range.step;
  return static_cast<int32_t>(std::clamp(
      snapped, static_cast<double>(range.min), static_cast<double>(range.max)));
}

std::optional<int32_t> AutoExposureMode(const Control& menu) {
  for (const int32_t mode :
       {kExposureAperturePriority, kExposureAuto, kExposureShutterPriority}) {
    if (HasMode(menu, mode)) {
      return mode;
    }
  }
  return std::nullopt;
}

std::optional<int32_t> ManualExposureMode(const Control& menu) {
  if (HasMode(menu, kExposureManual)) {
    return kExposureManual;
  }
  return std::nullopt;
}

double RoundExposureOffset(const double offset) {
  const double steps = std::round(offset / kExposureOffsetStep);
  return std::clamp(steps * kExposureOffsetStep, -kMaxExposureOffset,
                    kMaxExposureOffset);
}

int32_t ExposureValue(const ControlRange& range,
                      const int32_t base,
                      const double offset) {
  if (range.max <= range.min) {
    return range.min;
  }
  const double value = base * std::exp2(offset);
  const double steps = std::round((value - range.min) / range.step);
  const double snapped = range.min + steps * range.step;
  return static_cast<int32_t>(std::clamp(
      snapped, static_cast<double>(range.min), static_cast<double>(range.max)));
}

DeviceControls::DeviceControls(std::unique_ptr<ControlDevice> device)
    : device_(std::move(device)) {}

double DeviceControls::MaxZoom() {
  const auto controls = device_->List();
  const Control* zoom =
      FindControl(controls, kZoomAbsolute, Control::Kind::kRange);
  return zoom != nullptr ? MaxZoomLevel(zoom->range) : 1.0;
}

const char* DeviceControls::SetZoom(const double level) {
  const auto controls = device_->List();
  const Control* zoom =
      FindControl(controls, kZoomAbsolute, Control::Kind::kRange);
  if (zoom == nullptr || zoom->range.max <= zoom->range.min) {
    // No zoom, and none asked for.
    return nullptr;
  }
  return device_->Set(*zoom, ZoomValue(zoom->range, level))
             ? nullptr
             : "The camera did not take the zoom.";
}

const char* DeviceControls::LockExposure(const bool locked) {
  const auto controls = device_->List();
  const ExposureControls exposure = FindExposure(controls);
  const auto mode = exposure.menu == nullptr ? std::nullopt
                    : locked ? ManualExposureMode(*exposure.menu)
                             : AutoExposureMode(*exposure.menu);
  if (!mode) {
    if (!locked && exposure.menu == nullptr) {
      // A camera without the control chooses its exposure itself.
      return nullptr;
    }
    return locked ? "This camera's exposure cannot be locked."
                  : "This camera cannot choose its exposure.";
  }
  if (!locked && locked_ && exposure.time != nullptr && offset_ != 0.0) {
    // Back to the time it was locked at, which it may read when locked again.
    device_->Set(*exposure.time, base_);
  }
  if (locked && !locked_ && exposure.time != nullptr) {
    // The time it has now, which a camera in auto exposure may give as the
    // one it chose.
    base_ = device_->Value(*exposure.time).value_or(exposure.time->range.def);
  }
  if (!device_->Set(*exposure.menu, *mode)) {
    return "The camera did not take the exposure mode.";
  }
  locked_ = locked;
  if (locked && exposure.time != nullptr && offset_ != 0.0) {
    device_->Set(*exposure.time,
                 ExposureValue(exposure.time->range, base_, offset_));
  }
  return nullptr;
}

bool DeviceControls::TakesOffsets() {
  const auto controls = device_->List();
  return FindExposure(controls).offsets();
}

const char* DeviceControls::SetOffset(const double offset) {
  if (!locked_) {
    if (offset != 0.0) {
      return "This camera takes an exposure offset only with its exposure "
             "locked.";
    }
    offset_ = 0.0;
    return nullptr;
  }
  const auto controls = device_->List();
  const ExposureControls exposure = FindExposure(controls);
  if (exposure.time == nullptr ||
      !device_->Set(*exposure.time,
                    ExposureValue(exposure.time->range, base_, offset))) {
    return "The camera did not take the exposure time.";
  }
  offset_ = offset;
  return nullptr;
}

const char* DeviceControls::LockFocus(const bool locked) {
  const auto controls = device_->List();
  const Control* focus =
      FindControl(controls, kAutoFocus, Control::Kind::kBool);
  if (focus == nullptr) {
    // A fixed focus is as good as either.
    return nullptr;
  }
  return device_->Set(*focus, locked ? 0 : 1)
             ? nullptr
             : "The camera did not take the focus mode.";
}

void DeviceControls::Reset() {
  locked_ = false;
  base_ = 0;
  offset_ = 0.0;
  const auto controls = device_->List();
  if (const Control* menu = FindExposure(controls).menu) {
    if (const auto mode = AutoExposureMode(*menu)) {
      device_->Set(*menu, *mode);
    }
  }
  if (const Control* focus =
          FindControl(controls, kAutoFocus, Control::Kind::kBool)) {
    device_->Set(*focus, 1);
  }
}

}  // namespace camera_plugin
