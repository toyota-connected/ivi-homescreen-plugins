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

#include "exposure.h"

#include <algorithm>
#include <numeric>

namespace plugin_common_camera {

namespace {

constexpr double kTolerance = 0.05;
// A dark picture's luma is a few levels, and noise moves it by one.
constexpr double kLumaNoise = 1.0;
// Nearly white, where the brightness holds still however far the exposure has
// yet to come down.
constexpr double kWashedOutLuma = 200.0;
// Brighter than auto exposure aims for, by far, so a gain above the sensor's
// lowest is still to come down.
constexpr double kOverexposedLuma = 150.0;
constexpr double kLowestGain = 1.5;

bool Steady(const std::array<double, ExposureSettler::kFrames>& values,
            const double least) {
  const auto [low, high] = std::minmax_element(values.begin(), values.end());
  const double mean = std::accumulate(values.begin(), values.end(), 0.0) /
                      static_cast<double>(values.size());
  return *high - *low <= std::max(mean * kTolerance, least);
}

}  // namespace

bool ExposureSettler::Add(const double luma,
                          const std::optional<double> exposure,
                          const std::optional<double> gain) {
  lumas_.at(count_ % kFrames) = luma;
  exposures_.at(count_ % kFrames) = exposure.value_or(0.0);
  ++count_;
  if (!exposure && luma >= kWashedOutLuma) {
    return false;
  }
  // A PinePhone Pro's auto exposure stays at its most for over 20 frames once
  // the flash is lit, before it starts down.
  if (gain && *gain > kLowestGain && luma >= kOverexposedLuma) {
    return false;
  }
  return count_ >= kFrames && Steady(lumas_, kLumaNoise) &&
         Steady(exposures_, 0.0);
}

bool IsDark(const double luma, const std::optional<double> gain) {
  constexpr double kDarkLuma = 50.0;
  constexpr double kRaisedGain = 4.0;
  constexpr double kDarkLumaAlone = 35.0;
  return gain ? luma < kDarkLuma && *gain >= kRaisedGain
              : luma < kDarkLumaAlone;
}

double SampleLuma(const uint8_t* data,
                  const size_t stride,
                  const size_t step,
                  const uint32_t width,
                  const uint32_t height) {
  uint64_t sum = 0;
  uint64_t count = 0;
  for (size_t row = 0; row < height; row += 16) {
    const uint8_t* luma = data + row * stride;
    for (size_t x = 0; x < width; x += 8) {
      sum += luma[x * step];
      ++count;
    }
  }
  return count == 0 ? 0.0
                    : static_cast<double>(sum) / static_cast<double>(count);
}

}  // namespace plugin_common_camera
