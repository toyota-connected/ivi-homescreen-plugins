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

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar.h>

#include "engine.h"
#include "flutter_desktop_engine_state.h"
#include "view/flutter_view.h"

void CompositorRegionPlugin::ClearGroups(const flutter::EncodableList& types,
                                         const FlutterView* view) {
  for (auto const& encoded_types : types) {
    if (encoded_types.IsNull()) {
      continue;
    }
    std::string type = std::get<std::string>(encoded_types);
    view->ClearRegion(type);
  }
}

flutter::EncodableValue CompositorRegionPlugin::HandleGroups(
    const flutter::EncodableList& groups,
    const FlutterView* view) {
  flutter::EncodableList results;

  for (auto const& group : groups) {
    if (group.IsNull()) {
      continue;
    }
    auto arguments = std::get<flutter::EncodableMap>(group);

    std::string type;
    auto it = arguments.find(flutter::EncodableValue(kArgGroupType));
    if (it != arguments.end() && !it->second.IsNull()) {
      type = std::get<std::string>(it->second);
    }

    flutter::EncodableList encoded_regions;
    it = arguments.find(flutter::EncodableValue(kArgRegions));
    if (it != arguments.end() && !it->second.IsNull()) {
      encoded_regions = std::get<flutter::EncodableList>(it->second);
    }

    if (!encoded_regions.empty()) {
      std::vector<REGION_T> regions;
      for (auto const& region : encoded_regions) {
        auto args = std::get<flutter::EncodableMap>(region);

        auto x = 0;
        it = args.find(flutter::EncodableValue(kArgRegionX));
        if (it != args.end() && !it->second.IsNull()) {
          x = std::get<int32_t>(it->second);
        }

        auto y = 0;
        it = args.find(flutter::EncodableValue(kArgRegionY));
        if (it != args.end() && !it->second.IsNull()) {
          y = std::get<int32_t>(it->second);
        }

        auto width = 0;
        it = args.find(flutter::EncodableValue(kArgRegionWidth));
        if (it != args.end() && !it->second.IsNull()) {
          width = std::get<int>(it->second);
        }

        auto height = 0;
        it = args.find(flutter::EncodableValue(kArgRegionHeight));
        if (it != args.end() && !it->second.IsNull()) {
          height = std::get<int>(it->second);
        }

        regions.push_back({x, y, width, height});
      }
      view->SetRegion(type, regions);
      results.emplace_back(std::move(type));
    }
  }

  return flutter::EncodableValue(results);
}

namespace {

class CompositorRegionPluginImpl final : public flutter::Plugin {
 public:
  CompositorRegionPluginImpl(flutter::PluginRegistrar* registrar,
                             FlutterDesktopEngineState* engine_state)
      : engine_state_(engine_state),
        channel_(registrar->messenger(),
                 CompositorRegionPlugin::kChannelName,
                 &flutter::StandardMethodCodec::GetInstance()) {
    channel_.SetMethodCallHandler(
        [this](const flutter::MethodCall<flutter::EncodableValue>& call,
               std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
                   result) { HandleMethodCall(call, std::move(result)); });
  }

  ~CompositorRegionPluginImpl() override {
    channel_.SetMethodCallHandler(nullptr);
  }

 private:
  void HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue>& call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result) {
    if (call.method_name() != CompositorRegionPlugin::kMethodMask) {
      result->NotImplemented();
      return;
    }
    const auto args = std::get_if<flutter::EncodableMap>(call.arguments());
    if (args == nullptr) {
      result->Error("argument_error", "Invalid Arguments");
      return;
    }
    const auto* engine = engine_state_ ? engine_state_->engine : nullptr;
    const auto* view = engine ? engine->GetView() : nullptr;
    if (view == nullptr) {
      result->Error("no_view", "No Flutter view available");
      return;
    }

    /* Clear array */
    auto it = args->find(
        flutter::EncodableValue(CompositorRegionPlugin::kArgClear));
    if (it != args->end() && !it->second.IsNull()) {
      CompositorRegionPlugin::ClearGroups(
          std::get<flutter::EncodableList>(it->second), view);
    }

    /* Group array */
    it = args->find(
        flutter::EncodableValue(CompositorRegionPlugin::kArgGroups));
    if (it == args->end() || it->second.IsNull()) {
      result->Success();
      return;
    }
    result->Success(CompositorRegionPlugin::HandleGroups(
        std::get<flutter::EncodableList>(it->second), view));
  }

  FlutterDesktopEngineState* engine_state_;
  flutter::MethodChannel<flutter::EncodableValue> channel_;
};

}  // namespace

void CompositorRegionPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrar* registrar,
    FlutterDesktopEngineState* engine_state) {
  registrar->AddPlugin(
      std::make_unique<CompositorRegionPluginImpl>(registrar, engine_state));
}
