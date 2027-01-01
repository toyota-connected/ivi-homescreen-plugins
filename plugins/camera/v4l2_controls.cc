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

#include "v4l2_controls.h"

#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <string_view>
#include <utility>

#include "logging/logging.h"

namespace camera_plugin {

static_assert(kZoomAbsolute == V4L2_CID_ZOOM_ABSOLUTE);
static_assert(kAutoExposure == V4L2_CID_EXPOSURE_AUTO);
static_assert(kExposureAbsolute == V4L2_CID_EXPOSURE_ABSOLUTE);
static_assert(kAutoFocus == V4L2_CID_FOCUS_AUTO);

// static
std::unique_ptr<V4l2Controls> V4l2Controls::Make(const int fd) {
  v4l2_capability capability{};
  if (ioctl(fd, VIDIOC_QUERYCAP, &capability) != 0 ||
      std::string_view(reinterpret_cast<const char*>(capability.driver)) !=
          "uvcvideo") {
    close(fd);
    return nullptr;
  }
  return std::unique_ptr<V4l2Controls>(new V4l2Controls(fd));
}

V4l2Controls::~V4l2Controls() {
  close(fd_);
}

std::vector<Control> V4l2Controls::List() {
  std::vector<Control> controls;
  for (const uint32_t id :
       {kZoomAbsolute, kAutoExposure, kExposureAbsolute, kAutoFocus}) {
    v4l2_queryctrl query{};
    query.id = id;
    if (ioctl(fd_, VIDIOC_QUERYCTRL, &query) != 0 ||
        (query.flags & V4L2_CTRL_FLAG_DISABLED) != 0) {
      continue;
    }
    Control control;
    control.id = id;
    control.range = {query.minimum, query.maximum, std::max(query.step, 1),
                     query.default_value};
    if (query.type == V4L2_CTRL_TYPE_BOOLEAN) {
      control.kind = Control::Kind::kBool;
    } else if (query.type == V4L2_CTRL_TYPE_MENU) {
      control.kind = Control::Kind::kMenu;
      for (int32_t i = query.minimum; i <= query.maximum; ++i) {
        v4l2_querymenu item{};
        item.id = id;
        item.index = static_cast<uint32_t>(i);
        // It fails for those the camera does not have.
        if (ioctl(fd_, VIDIOC_QUERYMENU, &item) == 0) {
          control.menu.push_back(i);
        }
      }
    }
    controls.push_back(std::move(control));
  }
  return controls;
}

std::optional<int32_t> V4l2Controls::Value(const Control& control) {
  v4l2_control value{};
  value.id = control.id;
  if (ioctl(fd_, VIDIOC_G_CTRL, &value) != 0) {
    return std::nullopt;
  }
  return value.value;
}

bool V4l2Controls::Set(const Control& control, const int32_t value) {
  v4l2_control wanted{};
  wanted.id = control.id;
  wanted.value = value;
  const int res = ioctl(fd_, VIDIOC_S_CTRL, &wanted) != 0 ? errno : 0;
  ihs::log::debug("[V4l2Controls] {:#x} to {}: {}", control.id, value,
                  res == 0 ? "set" : std::strerror(res));
  return res == 0;
}

}  // namespace camera_plugin
