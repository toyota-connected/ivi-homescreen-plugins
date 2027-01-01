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

#include "sensor_controls.h"

#include <algorithm>
#include <cmath>

#include <libcamera/control_ids.h>

namespace camera_plugin {

namespace {

namespace lc = libcamera::controls;

// Beyond this a picture is a blur, though a sensor may take it.
constexpr double kMaxZoom = 8.0;

}  // namespace

// static
SensorControls::Exposure SensorControls::Offset(const Exposure& from,
                                                const double offset,
                                                const Exposure& least,
                                                const Exposure& most) {
  const double total = from.time * from.gain * std::exp2(offset);
  Exposure to;
  to.time = std::clamp(total / from.gain, least.time,
                       std::max(least.time, most.time));
  to.gain =
      std::clamp(total / to.time, least.gain, std::max(least.gain, most.gain));
  return to;
}

bool SensorControls::Has(const libcamera::ControlId& id) const {
  return infos_.find(&id) != infos_.end();
}

bool SensorControls::OffsetsItself() const {
  return Has(lc::ExposureValue);
}

void SensorControls::Configure(const libcamera::ControlInfoMap& infos,
                               const std::optional<int64_t> frame_duration) {
  const std::lock_guard lock(mutex_);
  infos_ = infos;
  least_ = {1.0, 1.0};
  most_ = {1e6, 1.0};
  if (const auto it = infos_.find(&lc::ExposureTime);
      it != infos_.end() &&
      it->second.min().type() == libcamera::ControlTypeInteger32) {
    least_.time = std::max(1, it->second.min().get<int32_t>());
    most_.time = it->second.max().get<int32_t>();
  }
  if (frame_duration) {
    most_.time = std::min(most_.time, static_cast<double>(*frame_duration));
  }
  if (const auto it = infos_.find(&lc::AnalogueGain);
      it != infos_.end() &&
      it->second.min().type() == libcamera::ControlTypeFloat) {
    least_.gain = it->second.min().get<float>();
    most_.gain = it->second.max().get<float>();
  }
  whole_ = {};
  smallest_ = {};
  if (const auto it = infos_.find(&lc::ScalerCrop);
      it != infos_.end() &&
      it->second.max().type() == libcamera::ControlTypeRectangle) {
    // The default has the shape of the pictures; the most is the sensor's.
    const libcamera::ControlValue& def = it->second.def();
    whole_ = def.type() == libcamera::ControlTypeRectangle &&
                     !def.get<libcamera::Rectangle>().isNull()
                 ? def.get<libcamera::Rectangle>()
                 : it->second.max().get<libcamera::Rectangle>();
    smallest_ = it->second.min().get<libcamera::Rectangle>().size();
  }
  focuses_ = false;
  if (const auto it = infos_.find(&lc::AfMode); it != infos_.end()) {
    const auto& modes = it->second.values();
    focuses_ = std::any_of(modes.begin(), modes.end(), [](const auto& mode) {
      return mode.template get<int32_t>() == lc::AfModeContinuous;
    });
  }
}

void SensorControls::Apply(libcamera::ControlList& controls) {
  const std::lock_guard lock(mutex_);
  if (Has(lc::AeEnable)) {
    controls.set(lc::AeEnable, !exposure_locked_);
    if (exposure_locked_ && base_ && Has(lc::ExposureTime)) {
      const Exposure exposure =
          Offset(*base_, offset_ - base_offset_, least_, most_);
      controls.set(lc::ExposureTime,
                   static_cast<int32_t>(std::lround(exposure.time)));
      if (Has(lc::AnalogueGain)) {
        controls.set(lc::AnalogueGain, static_cast<float>(exposure.gain));
      }
    }
  }
  if (OffsetsItself()) {
    controls.set(lc::ExposureValue, static_cast<float>(offset_));
  }
  if (focuses_) {
    // The lens stays where it is in the manual mode.
    controls.set(lc::AfMode,
                 static_cast<int32_t>(focus_locked_ ? lc::AfModeManual
                                                    : lc::AfModeContinuous));
  }
  if (!whole_.isNull() && MostZoom() > 1.0) {
    const libcamera::Size size(
        static_cast<unsigned int>(std::lround(whole_.width / zoom_)),
        static_cast<unsigned int>(std::lround(whole_.height / zoom_)));
    controls.set(lc::ScalerCrop, size.centeredTo(whole_.center()));
  }
}

void SensorControls::Told(const Exposure& exposure) {
  if (!(exposure.time > 0.0 && exposure.gain > 0.0)) {
    return;
  }
  const std::lock_guard lock(mutex_);
  last_ = exposure;
  if (exposure_locked_ && !base_) {
    // Locked before the first picture.
    base_ = exposure;
    base_offset_ = offset_;
  }
}

double SensorControls::MostZoom() const {
  if (whole_.isNull() || smallest_.isNull()) {
    return 1.0;
  }
  return std::clamp(
      std::min(static_cast<double>(whole_.width) / smallest_.width,
               static_cast<double>(whole_.height) / smallest_.height),
      1.0, kMaxZoom);
}

double SensorControls::MaxZoom() {
  const std::lock_guard lock(mutex_);
  return MostZoom();
}

const char* SensorControls::SetZoom(const double level) {
  const std::lock_guard lock(mutex_);
  zoom_ = std::clamp(level, 1.0, MostZoom());
  return nullptr;
}

const char* SensorControls::LockExposure(const bool locked) {
  const std::lock_guard lock(mutex_);
  if (!Has(lc::AeEnable)) {
    return locked ? "This camera's exposure cannot be locked." : nullptr;
  }
  if (locked && !exposure_locked_) {
    base_ = last_;
    base_offset_ = OffsetsItself() ? offset_ : 0.0;
  }
  exposure_locked_ = locked;
  return nullptr;
}

bool SensorControls::TakesOffsets() {
  const std::lock_guard lock(mutex_);
  return OffsetsItself() || (Has(lc::AeEnable) && Has(lc::ExposureTime));
}

const char* SensorControls::SetOffset(const double offset) {
  const std::lock_guard lock(mutex_);
  if (!exposure_locked_ && !OffsetsItself() && offset != 0.0) {
    return "This camera takes an exposure offset only with its exposure "
           "locked.";
  }
  if (exposure_locked_ && !base_ && offset != 0.0) {
    return "The camera has not told its exposure yet.";
  }
  offset_ = offset;
  return nullptr;
}

const char* SensorControls::LockFocus(const bool locked) {
  const std::lock_guard lock(mutex_);
  focus_locked_ = locked;
  return nullptr;
}

void SensorControls::Reset() {
  const std::lock_guard lock(mutex_);
  zoom_ = 1.0;
  exposure_locked_ = false;
  focus_locked_ = false;
  offset_ = 0.0;
  last_.reset();
  base_.reset();
  base_offset_ = 0.0;
}

}  // namespace camera_plugin
