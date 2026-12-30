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

static_assert(camera_plugin::kExposureControl == SPA_PROP_exposure);

namespace camera_plugin {

namespace {

// The levels across a range whose least is not above 0.
constexpr double kUnscaledMaxLevel = 4.0;

}  // namespace

std::optional<Control> ReadControl(const spa_pod* prop_info) {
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
  if (values == nullptr || count == 0 || values->size < sizeof(int32_t) ||
      (values->type != SPA_TYPE_Int && values->type != SPA_TYPE_Bool)) {
    return std::nullopt;
  }
  // The default first; a bool's body is an int as well.
  const auto* v = static_cast<const int32_t*>(SPA_POD_BODY_CONST(values));
  Control control;
  control.id = id;
  if (values->type == SPA_TYPE_Bool) {
    if (choice != SPA_CHOICE_None && choice != SPA_CHOICE_Enum) {
      return std::nullopt;
    }
    control.kind = Control::Kind::kBool;
    control.range = {0, 1, 1, v[0] != 0 ? 1 : 0};
    return control;
  }
  // Then the least and the most, then for a step the step.
  if (choice == SPA_CHOICE_Range && count >= 3) {
    control.range = {v[1], v[2], 1, v[0]};
  } else if (choice == SPA_CHOICE_Step && count >= 4) {
    control.range = {v[1], v[2], std::max(v[3], 1), v[0]};
  } else if (choice == SPA_CHOICE_Enum && count >= 2) {
    control.kind = Control::Kind::kMenu;
    control.menu.assign(v + 1, v + count);
  } else if (choice == SPA_CHOICE_None) {
    // A V4L2 menu: its values are in the labels, each before its name.
    const spa_pod_prop* labels =
        spa_pod_object_find_prop(object, nullptr, SPA_PROP_INFO_labels);
    if (labels == nullptr || !spa_pod_is_struct(&labels->value)) {
      return std::nullopt;
    }
    control.kind = Control::Kind::kMenu;
    // Walked by hand: older SPA headers' SPA_POD_STRUCT_FOREACH is not C++.
    const void* body = SPA_POD_BODY_CONST(&labels->value);
    const uint32_t size = SPA_POD_BODY_SIZE(&labels->value);
    for (const auto* item = static_cast<const spa_pod*>(body);
         spa_pod_is_inside(body, size, item);
         item = static_cast<const spa_pod*>(spa_pod_next(item))) {
      int32_t value = 0;
      if (spa_pod_get_int(item, &value) == 0) {
        control.menu.push_back(value);
      }
    }
  } else {
    return std::nullopt;
  }
  if (control.kind == Control::Kind::kMenu) {
    if (control.menu.empty()) {
      return std::nullopt;
    }
    const auto [least, most] =
        std::minmax_element(control.menu.begin(), control.menu.end());
    control.range = {*least, *most, 1, v[0]};
  }
  if (control.range.max < control.range.min) {
    return std::nullopt;
  }
  return control;
}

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

std::map<uint32_t, int32_t> ReadControlValues(const spa_pod* props) {
  std::map<uint32_t, int32_t> values;
  if (props == nullptr ||
      !spa_pod_is_object_type(props, SPA_TYPE_OBJECT_Props)) {
    return values;
  }
  const spa_pod_prop* prop = nullptr;
  SPA_POD_OBJECT_FOREACH(reinterpret_cast<const spa_pod_object*>(props), prop) {
    int32_t value = 0;
    bool flag = false;
    if (spa_pod_get_int(&prop->value, &value) == 0) {
      values[prop->key] = value;
    } else if (spa_pod_get_bool(&prop->value, &flag) == 0) {
      values[prop->key] = flag ? 1 : 0;
    }
  }
  return values;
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

namespace {

bool HasMode(const Control& menu, const int32_t mode) {
  return std::find(menu.menu.begin(), menu.menu.end(), mode) != menu.menu.end();
}

}  // namespace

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

}  // namespace camera_plugin
