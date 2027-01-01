/*
 * Copyright 2020-2025 Toyota Connected North America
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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERA_OFFERS_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERA_OFFERS_H

#include <vector>

#include "camera/camera_modes.h"

struct spa_pod;

// Adds the offers in |param|, one of a node's EnumFormat, to |offers|.  Formats
// the plugin cannot show add none.
void AddCameraOffers(const spa_pod* param, std::vector<CameraOffer>& offers);

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_OFFERS_H
