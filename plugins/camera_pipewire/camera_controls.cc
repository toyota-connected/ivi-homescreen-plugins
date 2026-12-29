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

#include "camera_controls.h"

#include <algorithm>
#include <cmath>

#include <spa/param/props.h>
#include <spa/pod/iter.h>
#include <spa/pod/parser.h>

namespace camera_plugin {

namespace {

// The levels across a range whose least is not above 0.
constexpr double kUnscaledMaxLevel = 4.0;

}  // namespace

std::optional<IntControl> ReadIntControl(const spa_pod* prop_info) {
  if (prop_info == nullptr ||
      !spa_pod_is_object_type(prop_info, SPA_TYPE_OBJECT_PropInfo)) {
    return std::nullopt;
  }
  const auto* object = reinterpret_cast<const spa_pod_object*>(prop_info);
  const spa_pod_prop* id_prop =
      spa_pod_object_find_prop(object, nullptr, SPA_PROP_INFO_id);
  const spa_pod_prop* type_prop =
      spa_pod_object_find_prop(object, nullptr, SPA_PROP_INFO_type);
  uint32_t id = 0;
  if (id_prop == nullptr || type_prop == nullptr ||
      spa_pod_get_id(&id_prop->value, &id) < 0) {
    return std::nullopt;
  }
  uint32_t count = 0;
  uint32_t choice = 0;
  const spa_pod* values =
      spa_pod_get_values(&type_prop->value, &count, &choice);
  if (values == nullptr || values->type != SPA_TYPE_Int ||
      values->size < sizeof(int32_t)) {
    return std::nullopt;
  }
  const auto* v = static_cast<const int32_t*>(SPA_POD_BODY_CONST(values));
  IntControl control;
  control.id = id;
  // The default, then the least and the most, then for a step the step.
  if (choice == SPA_CHOICE_Range && count >= 3) {
    control.range = {v[1], v[2], 1, v[0]};
  } else if (choice == SPA_CHOICE_Step && count >= 4) {
    control.range = {v[1], v[2], std::max(v[3], 1), v[0]};
  } else {
    return std::nullopt;
  }
  if (control.range.max < control.range.min) {
    return std::nullopt;
  }
  return control;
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

}  // namespace camera_plugin
