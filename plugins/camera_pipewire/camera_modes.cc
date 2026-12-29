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

#include "camera_modes.h"

#include <algorithm>
#include <cmath>

#include <spa/param/format-utils.h>
#include <spa/param/format.h>
#include <spa/param/video/raw.h>
#include <spa/pod/iter.h>

namespace {

uint64_t Area(const CameraSize& size) {
  return static_cast<uint64_t>(size.width) * size.height;
}

bool Fits(const CameraSize& size, const CameraSize& in) {
  return size.width <= in.width && size.height <= in.height;
}

// The size of |offer| that is best for |wish|.
CameraSize BestSize(const CameraOffer& offer, const CameraWish& wish) {
  if (offer.min_size == offer.max_size) {
    return offer.min_size;
  }
  CameraSize size = wish.size.value_or(offer.max_size);
  size.width = std::clamp(std::min(size.width, wish.limit),
                          offer.min_size.width, offer.max_size.width);
  size.height = std::clamp(std::min(size.height, wish.limit),
                           offer.min_size.height, offer.max_size.height);
  // Both formats hold pixels in pairs.
  if (size.width % 2 != 0 && size.width > offer.min_size.width) {
    --size.width;
  }
  return size;
}

// Whether |a| is a better size than |b|.
bool BetterSize(const CameraSize& a,
                const CameraSize& b,
                const CameraWish& wish) {
  if (!wish.size) {
    return Area(a) > Area(b);
  }
  const bool a_fits = Fits(a, *wish.size);
  if (a_fits != Fits(b, *wish.size)) {
    return a_fits;
  }
  return a_fits ? Area(a) > Area(b) : Area(a) < Area(b);
}

// Cameras say 30000/1001 for 30.
bool Reaches(const CameraRate& rate, const double fps) {
  return rate.value() >= fps * 0.99;
}

// Whether |a| is a better rate than |b|.
bool BetterRate(const CameraRate& a, const CameraRate& b, const double fps) {
  const bool a_reaches = Reaches(a, fps);
  if (a_reaches != Reaches(b, fps)) {
    return a_reaches;
  }
  return a_reaches ? a.value() < b.value() : a.value() > b.value();
}

std::optional<CameraRate> BestRate(const CameraOffer& offer, const double fps) {
  if (offer.min_rate && offer.max_rate) {
    const CameraRate wanted{static_cast<uint32_t>(std::lround(fps * 1000)),
                            1000};
    if (wanted.value() >= offer.max_rate->value()) {
      return offer.max_rate;
    }
    if (wanted.value() <= offer.min_rate->value()) {
      return offer.min_rate;
    }
    return wanted.num % 1000 == 0 ? CameraRate{wanted.num / 1000, 1} : wanted;
  }
  std::optional<CameraRate> best;
  for (const auto& rate : offer.rates) {
    if (!best || BetterRate(rate, *best, fps)) {
      best = rate;
    }
  }
  return best;
}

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

// The order a camera with more than one in the same size and rate is asked
// for: YUY2, which can be drawn from dma-bufs, before NV12, before MJPEG.
int Preference(const CameraFormat format) {
  switch (format) {
    case CameraFormat::kYuy2:
      return 0;
    case CameraFormat::kNv12:
      return 1;
    case CameraFormat::kMjpeg:
      break;
  }
  return 2;
}

}  // namespace

const char* CameraFormatName(const CameraFormat format) {
  switch (format) {
    case CameraFormat::kYuy2:
      return "YUY2";
    case CameraFormat::kNv12:
      return "NV12";
    case CameraFormat::kMjpeg:
      break;
  }
  return "MJPEG";
}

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

std::optional<CameraMode> ChooseCameraMode(
    const std::vector<CameraOffer>& offers,
    const CameraWish& wish) {
  std::optional<CameraMode> best;
  for (const auto& offer : offers) {
    if (wish.format && offer.format != *wish.format) {
      continue;
    }
    const CameraMode mode{offer.format, BestSize(offer, wish),
                          BestRate(offer, wish.fps)};
    if (Area(mode.size) == 0 || mode.size.width > wish.limit ||
        mode.size.height > wish.limit) {
      continue;
    }
    if (!best) {
      best = mode;
      continue;
    }
    if (!(mode.size == best->size)) {
      if (BetterSize(mode.size, best->size, wish)) {
        best = mode;
      }
      continue;
    }
    const bool faster = mode.rate && best->rate &&
                        BetterRate(*mode.rate, *best->rate, wish.fps);
    const bool same = mode.rate == best->rate;
    if (faster ||
        (same && Preference(mode.format) < Preference(best->format))) {
      best = mode;
    }
  }
  return best;
}
