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
