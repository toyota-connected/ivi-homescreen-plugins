// Copyright 2020 Toyota Connected North America
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "comp_region.h"

#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar.h>

#include "flutter_desktop_engine_state.h"
#include "shell/libflutter_engine.h"
#include "view/flutter_view.h"
#include "wayland/window.h"

namespace {

using flutter::EncodableList;
using flutter::EncodableMap;
using flutter::EncodableValue;
using Region = CompositorRegionPlugin::REGION_T;

constexpr char kTypeInput[] = "input";
constexpr char kTypeOpaque[] = "opaque";

// Coordinates beyond this are not a real surface; rejecting them also keeps the
// double -> int32 conversions below well defined.
constexpr double kMaxCoordinate = 1.0e8;

struct Group {
  std::string type;
  std::vector<Region> regions;
};

struct Request {
  std::vector<std::string> clear;
  std::vector<Group> groups;
};

bool IsMaskType(const std::string& type) {
  return type == kTypeInput || type == kTypeOpaque;
}

std::optional<double> AsNumber(const EncodableValue& value) {
  if (const auto* i = std::get_if<int32_t>(&value)) {
    return static_cast<double>(*i);
  }
  if (const auto* l = std::get_if<int64_t>(&value)) {
    return static_cast<double>(*l);
  }
  if (const auto* d = std::get_if<double>(&value)) {
    return *d;
  }
  return std::nullopt;
}

// A missing or null key is 0; a present key of the wrong type is an error.
bool ReadNumber(const EncodableMap& map,
                const char* key,
                double* out,
                std::string* error) {
  const auto it = map.find(EncodableValue(key));
  if (it == map.end() || it->second.IsNull()) {
    *out = 0.0;
    return true;
  }
  const auto number = AsNumber(it->second);
  if (!number.has_value() || !std::isfinite(*number) ||
      std::fabs(*number) > kMaxCoordinate) {
    *error = std::string("'") + key + "' must be a finite number";
    return false;
  }
  *out = *number;
  return true;
}

// One rectangle, Flutter logical px -> Wayland surface coordinates. The origin
// rounds down and the far edge rounds up, so scaling never shrinks a mask.
bool ParseRegion(const EncodableValue& encoded,
                 const double pixel_ratio,
                 Region* out,
                 std::string* error) {
  const auto* map = std::get_if<EncodableMap>(&encoded);
  if (map == nullptr) {
    *error = "each entry in 'regions' must be a map";
    return false;
  }
  double x = 0, y = 0, width = 0, height = 0;
  if (!ReadNumber(*map, CompositorRegionPlugin::kArgRegionX, &x, error) ||
      !ReadNumber(*map, CompositorRegionPlugin::kArgRegionY, &y, error) ||
      !ReadNumber(*map, CompositorRegionPlugin::kArgRegionWidth, &width,
                  error) ||
      !ReadNumber(*map, CompositorRegionPlugin::kArgRegionHeight, &height,
                  error)) {
    return false;
  }
  if (width < 0 || height < 0) {
    *error = "'width' and 'height' must not be negative";
    return false;
  }
  const double left = std::floor(x * pixel_ratio);
  const double top = std::floor(y * pixel_ratio);
  const double right = std::ceil((x + width) * pixel_ratio);
  const double bottom = std::ceil((y + height) * pixel_ratio);
  *out = {static_cast<int32_t>(left), static_cast<int32_t>(top),
          static_cast<int32_t>(right - left),
          static_cast<int32_t>(bottom - top)};
  return true;
}

// Validates the whole request before anything is applied, so a bad entry
// cannot leave a half-applied mask. Nothing here can throw: every access is a
// get_if.
bool ParseRequest(const EncodableMap& args,
                  const double pixel_ratio,
                  Request* out,
                  std::string* error) {
  auto it = args.find(EncodableValue(CompositorRegionPlugin::kArgClear));
  if (it != args.end() && !it->second.IsNull()) {
    const auto* list = std::get_if<EncodableList>(&it->second);
    if (list == nullptr) {
      *error = "'clear' must be a list of strings";
      return false;
    }
    for (const auto& entry : *list) {
      if (entry.IsNull()) {
        continue;
      }
      const auto* type = std::get_if<std::string>(&entry);
      if (type == nullptr || !IsMaskType(*type)) {
        *error = R"('clear' entries must be "input" or "opaque")";
        return false;
      }
      out->clear.push_back(*type);
    }
  }

  it = args.find(EncodableValue(CompositorRegionPlugin::kArgGroups));
  if (it == args.end() || it->second.IsNull()) {
    return true;
  }
  const auto* groups = std::get_if<EncodableList>(&it->second);
  if (groups == nullptr) {
    *error = "'groups' must be a list of maps";
    return false;
  }
  for (const auto& encoded_group : *groups) {
    if (encoded_group.IsNull()) {
      continue;
    }
    const auto* group = std::get_if<EncodableMap>(&encoded_group);
    if (group == nullptr) {
      *error = "each entry in 'groups' must be a map";
      return false;
    }

    const auto type_it =
        group->find(EncodableValue(CompositorRegionPlugin::kArgGroupType));
    const std::string* type = type_it == group->end()
                                  ? nullptr
                                  : std::get_if<std::string>(&type_it->second);
    if (type == nullptr || !IsMaskType(*type)) {
      *error = R"('type' must be "input" or "opaque")";
      return false;
    }

    const auto regions_it =
        group->find(EncodableValue(CompositorRegionPlugin::kArgRegions));
    if (regions_it == group->end() || regions_it->second.IsNull()) {
      continue;  // no 'regions' key: leave this mask alone
    }
    const auto* regions = std::get_if<EncodableList>(&regions_it->second);
    if (regions == nullptr) {
      *error = "'regions' must be a list of maps";
      return false;
    }

    Group parsed{*type, {}};
    for (const auto& encoded_region : *regions) {
      Region region{};
      if (!ParseRegion(encoded_region, pixel_ratio, &region, error)) {
        return false;
      }
      parsed.regions.push_back(region);
    }
    // An empty list is meaningful: it sets an empty region.
    out->groups.push_back(std::move(parsed));
  }
  return true;
}

// Ratio from Flutter logical px to Wayland surface coordinates. That is the
// window's base pixel ratio: Flutter's own ratio is base * output scale, and
// the surface is physical / output scale. FlutterView::PixelRatio() is private,
// and shells that predate WaylandWindow::BasePixelRatio() expose nothing
// equivalent, so those fall back to 1.0 (callers send surface coordinates).
template <typename Window>
auto BaseRatio(const Window& window,
               int) -> decltype(static_cast<double>(window.BasePixelRatio())) {
  return window.BasePixelRatio();
}
template <typename Window>
double BaseRatio(const Window&, long) {
  return 1.0;
}

class CompositorRegionPluginImpl final : public flutter::Plugin {
 public:
  CompositorRegionPluginImpl(flutter::PluginRegistrar* registrar,
                             FlutterDesktopEngineState* engine_state)
      : engine_state_(engine_state),
        channel_(registrar->messenger(),
                 CompositorRegionPlugin::kChannelName,
                 &flutter::StandardMethodCodec::GetInstance()) {
    channel_.SetMethodCallHandler(
        [this](const flutter::MethodCall<EncodableValue>& call,
               std::unique_ptr<flutter::MethodResult<EncodableValue>> result) {
          HandleMethodCall(call, std::move(result));
        });
  }

  ~CompositorRegionPluginImpl() override {
    channel_.SetMethodCallHandler(nullptr);
  }

 private:
  // The view comes from the view controller, which every shell version sets
  // when the view is constructed. engine_state->engine is only set
  // unconditionally by newer shells.
  [[nodiscard]] FlutterView* GetView() const {
    if (engine_state_ == nullptr || engine_state_->view_controller == nullptr) {
      return nullptr;
    }
    return engine_state_->view_controller->view;
  }

  void HandleMethodCall(
      const flutter::MethodCall<EncodableValue>& call,
      std::unique_ptr<flutter::MethodResult<EncodableValue>> result) {
    if (call.method_name() != CompositorRegionPlugin::kMethodMask) {
      result->NotImplemented();
      return;
    }
    const auto* args = std::get_if<EncodableMap>(call.arguments());
    if (args == nullptr) {
      result->Error("argument_error", "Invalid Arguments");
      return;
    }
    FlutterView* view = GetView();
    if (view == nullptr) {
      result->Error("no_view", "No Flutter view available");
      return;
    }
    // Regions are Wayland surface state. On DRM or software backends there is
    // no window or display to apply them to.
    const auto window = view->GetWindow();
    if (window == nullptr || view->GetDisplay() == nullptr) {
      result->Error("unsupported_backend",
                    "comp_region requires the Wayland backend");
      return;
    }

    double ratio = BaseRatio(*window, 0);
    if (!std::isfinite(ratio) || ratio <= 0.0) {
      ratio = 1.0;
    }

    Request request;
    std::string error;
    if (!ParseRequest(*args, ratio, &request, &error)) {
      result->Error("argument_error", error);
      return;
    }

    for (const auto& type : request.clear) {
      view->ClearRegion(type);
    }
    EncodableList applied;
    for (const auto& group : request.groups) {
      view->SetRegion(group.type, group.regions);
      applied.emplace_back(group.type);
    }

    // SetRegion/ClearRegion only change pending surface state; it takes effect
    // on the next commit. Ask for a frame so an idle app does not wait.
    if (!request.clear.empty() || !request.groups.empty()) {
      ScheduleFrame();
    }
    result->Success(EncodableValue(std::move(applied)));
  }

  void ScheduleFrame() const {
    if (engine_state_->flutter_engine != nullptr &&
        LibFlutterEngine->ScheduleFrame != nullptr) {
      LibFlutterEngine->ScheduleFrame(engine_state_->flutter_engine);
    }
  }

  FlutterDesktopEngineState* engine_state_;
  flutter::MethodChannel<EncodableValue> channel_;
};

}  // namespace

void CompositorRegionPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrar* registrar,
    FlutterDesktopEngineState* engine_state) {
  registrar->AddPlugin(
      std::make_unique<CompositorRegionPluginImpl>(registrar, engine_state));
}
