/*
 * Copyright 2020 Toyota Connected North America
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

#pragma once

#include <cstdint>

#include <flutter/standard_method_codec.h>
#include <shell/platform/embedder/embedder.h>

struct FlutterDesktopEngineState;

namespace flutter {
class PluginRegistrar;
}

class CompositorRegionPlugin {
 public:
  static constexpr char kChannelName[] = "comp_region";

  static constexpr char kMethodMask[] = "mask";

  /* array of mask types to clear: "input" and/or "opaque" */
  static constexpr char kArgClear[] = "clear";

  /* array */
  static constexpr char kArgGroups[] = "groups";

  /* mask type - input or opaque */
  static constexpr char kArgGroupType[] = "type";

  /* rectangle array. An empty list makes the region empty: input becomes
   * fully click-through, opaque becomes "nothing opaque". */
  static constexpr char kArgRegions[] = "regions";

  /* members of rectangle array, in Flutter logical pixels; the plugin scales
   * them to Wayland surface coordinates with the view's pixel ratio. */
  static constexpr char kArgRegionX[] = "x";
  static constexpr char kArgRegionY[] = "y";
  static constexpr char kArgRegionWidth[] = "width";
  static constexpr char kArgRegionHeight[] = "height";

  /* Wayland surface coordinates, as handed to FlutterView::SetRegion */
  typedef struct {
    int32_t x;
    int32_t y;
    int32_t width;
    int32_t height;
  } REGION_T;

  /**
   * @brief Register the `comp_region` method channel on the registrar.
   * @param[in] registrar The plugin registrar.
   * @param[in] engine_state Engine state; the view is resolved from it when a
   * call arrives, so registration may happen before the view exists.
   * @return void
   * @relation
   * flutter
   */
  static void RegisterWithRegistrar(flutter::PluginRegistrar* registrar,
                                    FlutterDesktopEngineState* engine_state);
};
