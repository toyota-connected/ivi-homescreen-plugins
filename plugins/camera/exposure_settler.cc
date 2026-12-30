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

#include "exposure_settler.h"

#include <algorithm>
#include <numeric>

namespace camera_plugin {

namespace {

constexpr double kTolerance = 0.05;
// A dark picture's luma is a few levels, and noise moves it by one.
constexpr double kLumaNoise = 1.0;

bool Steady(const std::array<double, ExposureSettler::kFrames>& values,
            const double least) {
  const auto [low, high] = std::minmax_element(values.begin(), values.end());
  const double mean = std::accumulate(values.begin(), values.end(), 0.0) /
                      static_cast<double>(values.size());
  return *high - *low <= std::max(mean * kTolerance, least);
}

}  // namespace

bool ExposureSettler::Add(const double luma,
                          const std::optional<double> exposure) {
  lumas_.at(count_ % kFrames) = luma;
  exposures_.at(count_ % kFrames) = exposure.value_or(0.0);
  ++count_;
  return count_ >= kFrames && Steady(lumas_, kLumaNoise) &&
         Steady(exposures_, 0.0);
}

}  // namespace camera_plugin
