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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERA_CONTROLS_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERA_CONTROLS_H

#include <cstdint>
#include <map>
#include <optional>

#include "camera/device_controls.h"

struct spa_pod;

namespace camera_plugin {

// PipeWire gives a V4L2 camera's controls as properties numbered from
// SPA_PROP_START_CUSTOM by their V4L2 ids, but for a few it has properties of
// its own for.
constexpr uint32_t kCustomControls = 0x1000000;
// V4L2_CID_ZOOM_ABSOLUTE.
constexpr uint32_t kZoomAbsoluteControl = kCustomControls + kZoomAbsolute;
// V4L2_CID_EXPOSURE_AUTO, a menu of the V4L2_EXPOSURE_* modes.
constexpr uint32_t kAutoExposureControl = kCustomControls + kAutoExposure;
// V4L2_CID_EXPOSURE_ABSOLUTE, which PipeWire gives as SPA_PROP_exposure.
constexpr uint32_t kExposureControl = 0x20006;
constexpr uint32_t kExposureAbsoluteControl =
    kCustomControls + kExposureAbsolute;
// V4L2_CID_FOCUS_AUTO, continuous autofocus on or off.
constexpr uint32_t kAutoFocusControl = kCustomControls + kAutoFocus;

// The control |prop_info| describes, if it is one of these kinds.
std::optional<Control> ReadControl(const spa_pod* prop_info);
// The integer and bool values in |props|, one of a node's Props, by key.
std::map<uint32_t, int32_t> ReadControlValues(const spa_pod* props);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_CONTROLS_H
