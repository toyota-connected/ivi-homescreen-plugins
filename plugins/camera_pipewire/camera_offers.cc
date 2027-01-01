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

#include "camera_offers.h"

#include <algorithm>

#include <spa/param/format-utils.h>
#include <spa/param/format.h>
#include <spa/param/video/raw.h>
#include <spa/pod/iter.h>

namespace {

// The values of a property and how they are to be read.
struct Values {
  const void* data{};
  uint32_t count{};
  uint32_t choice{SPA_CHOICE_None};
};

Values GetValues(const spa_pod* param,
                 const uint32_t key,
                 const uint32_t type,
                 const uint32_t size) {
  const spa_pod_prop* prop = spa_pod_find_prop(param, nullptr, key);
  if (prop == nullptr) {
    return {};
  }
  Values values;
  const spa_pod* pod =
      spa_pod_get_values(&prop->value, &values.count, &values.choice);
  if (pod == nullptr || pod->type != type || pod->size < size) {
    return {};
  }
  values.data = SPA_POD_BODY_CONST(pod);
  if (values.choice == SPA_CHOICE_None) {
    values.count = std::min(values.count, 1U);
  }
  return values;
}

bool IsRange(const Values& values) {
  return (values.choice == SPA_CHOICE_Range ||
          values.choice == SPA_CHOICE_Step) &&
         values.count >= 3;
}

// The first value of an enumeration is its default, and comes again after it.
uint32_t FirstOf(const Values& values) {
  return values.choice == SPA_CHOICE_Enum && values.count > 1 ? 1 : 0;
}

bool OffersRaw(const spa_pod* param, const uint32_t format) {
  const Values values =
      GetValues(param, SPA_FORMAT_VIDEO_format, SPA_TYPE_Id, sizeof(uint32_t));
  const auto* ids = static_cast<const uint32_t*>(values.data);
  return ids != nullptr &&
         std::find(ids, ids + values.count, format) != ids + values.count;
}

}  // namespace

void AddCameraOffers(const spa_pod* param, std::vector<CameraOffer>& offers) {
  uint32_t type = 0;
  uint32_t subtype = 0;
  if (param == nullptr || spa_format_parse(param, &type, &subtype) < 0 ||
      type != SPA_MEDIA_TYPE_video) {
    return;
  }
  // One raw format can list several pixel formats: an offer for each that can
  // be shown.
  std::vector<CameraFormat> formats;
  if (subtype == SPA_MEDIA_SUBTYPE_mjpg) {
    formats.push_back(CameraFormat::kMjpeg);
  } else if (subtype == SPA_MEDIA_SUBTYPE_raw &&
             // For dma-buf, which the plugin does not take.  The same is
             // offered without.
             spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) ==
                 nullptr) {
    if (OffersRaw(param, SPA_VIDEO_FORMAT_YUY2)) {
      formats.push_back(CameraFormat::kYuy2);
    }
    if (OffersRaw(param, SPA_VIDEO_FORMAT_NV12)) {
      formats.push_back(CameraFormat::kNv12);
    }
  }
  if (formats.empty()) {
    return;
  }
  CameraOffer offer;

  const Values rates = GetValues(param, SPA_FORMAT_VIDEO_framerate,
                                 SPA_TYPE_Fraction, sizeof(spa_fraction));
  if (const auto* r = static_cast<const spa_fraction*>(rates.data);
      r != nullptr) {
    if (IsRange(rates)) {
      offer.min_rate = CameraRate{r[1].num, r[1].denom};
      offer.max_rate = CameraRate{r[2].num, r[2].denom};
    } else {
      for (uint32_t i = FirstOf(rates); i < rates.count; ++i) {
        offer.rates.push_back({r[i].num, r[i].denom});
      }
    }
  }

  const Values sizes = GetValues(param, SPA_FORMAT_VIDEO_size,
                                 SPA_TYPE_Rectangle, sizeof(spa_rectangle));
  const auto* s = static_cast<const spa_rectangle*>(sizes.data);
  if (s == nullptr) {
    return;
  }
  for (const CameraFormat format : formats) {
    offer.format = format;
    if (IsRange(sizes)) {
      offer.min_size = {s[1].width, s[1].height};
      offer.max_size = {s[2].width, s[2].height};
      offers.push_back(offer);
      continue;
    }
    for (uint32_t i = FirstOf(sizes); i < sizes.count; ++i) {
      offer.min_size = offer.max_size = {s[i].width, s[i].height};
      offers.push_back(offer);
    }
  }
}
