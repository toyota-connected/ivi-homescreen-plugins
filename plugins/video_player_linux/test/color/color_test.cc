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

// YuvToRgb against the 8-bit codes the standards give for white, black and
// the primaries, so a mistake in the matrix cannot be repeated here.

#include "dmabuf_import.h"

#include <array>

#include <gtest/gtest.h>

namespace {

using Triple = std::array<float, 3>;

struct Case {
  const char* name;
  GstVideoColorMatrix matrix;
  GstVideoColorRange range;
  Triple red;  // Y, U, V
  Triple green;
  Triple blue;
};

Triple Convert(const Case& c, const Triple& yuv) {
  GstVideoColorimetry color{};
  color.matrix = c.matrix;
  color.range = c.range;
  std::array<float, 9> m{};
  std::array<float, 3> offset{};
  video_player_linux::dmabuf_import::YuvToRgb(color, m, offset);
  Triple rgb{};
  for (size_t row = 0; row < 3; ++row) {
    for (size_t col = 0; col < 3; ++col) {
      rgb[row] += m[col * 3 + row] * (yuv[col] - offset[col] * 255.0f);
    }
  }
  return rgb;
}

class Color : public testing::TestWithParam<Case> {};

TEST_P(Color, KnownCodes) {
  const Case& c = GetParam();
  const bool full = c.range == GST_VIDEO_COLOR_RANGE_0_255;
  const float white = full ? 255.0f : 235.0f;
  const float black = full ? 0.0f : 16.0f;
  const std::array<std::pair<Triple, Triple>, 5> codes = {{
      {{white, 128, 128}, {255, 255, 255}},
      {{black, 128, 128}, {0, 0, 0}},
      {c.red, {255, 0, 0}},
      {c.green, {0, 255, 0}},
      {c.blue, {0, 0, 255}},
  }};
  for (const auto& [yuv, rgb] : codes) {
    const Triple got = Convert(c, yuv);
    for (size_t i = 0; i < 3; ++i) {
      EXPECT_NEAR(got[i], rgb[i], 2.0f) << "channel " << i;
    }
  }
}

INSTANTIATE_TEST_SUITE_P(Standards,
                         Color,
                         testing::Values(Case{"Bt601",
                                              GST_VIDEO_COLOR_MATRIX_BT601,
                                              GST_VIDEO_COLOR_RANGE_16_235,
                                              {81, 90, 240},
                                              {145, 54, 34},
                                              {41, 240, 110}},
                                         Case{"Bt709",
                                              GST_VIDEO_COLOR_MATRIX_BT709,
                                              GST_VIDEO_COLOR_RANGE_16_235,
                                              {63, 102, 240},
                                              {173, 42, 26},
                                              {32, 240, 118}},
                                         Case{"Bt601Full",
                                              GST_VIDEO_COLOR_MATRIX_BT601,
                                              GST_VIDEO_COLOR_RANGE_0_255,
                                              {76, 85, 255.5},
                                              {150, 44, 21},
                                              {29, 255.5, 107}},
                                         // Untagged video is BT.601 limited.
                                         Case{"Unknown",
                                              GST_VIDEO_COLOR_MATRIX_UNKNOWN,
                                              GST_VIDEO_COLOR_RANGE_UNKNOWN,
                                              {81, 90, 240},
                                              {145, 54, 34},
                                              {41, 240, 110}}),
                         [](const auto& test) {
                           return std::string(test.param.name);
                         });

}  // namespace
