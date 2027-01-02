/*
 * Copyright 2020-2026 Toyota Connected North America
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

#include "i420.h"

#include <array>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

namespace {

struct Planes {
  std::vector<uint8_t> y;
  std::vector<uint8_t> u;
  std::vector<uint8_t> v;
};

Planes Convert(const std::vector<uint8_t>& rgb, int width, int height) {
  const int chroma_width = (width + 1) / 2;
  const int chroma_height = (height + 1) / 2;
  Planes planes;
  planes.y.resize(static_cast<size_t>(width) * static_cast<size_t>(height));
  planes.u.resize(static_cast<size_t>(chroma_width) *
                  static_cast<size_t>(chroma_height));
  planes.v.resize(planes.u.size());
  camera_plugin::RgbToI420(rgb.data(), width * 3, width, height,
                           planes.y.data(), width, planes.u.data(),
                           chroma_width, planes.v.data(), chroma_width);
  return planes;
}

std::vector<uint8_t> Fill(int width, int height, std::array<uint8_t, 3> rgb) {
  std::vector<uint8_t> out;
  for (int i = 0; i < width * height; ++i) {
    out.insert(out.end(), rgb.begin(), rgb.end());
  }
  return out;
}

struct Expected {
  std::array<uint8_t, 3> rgb;
  uint8_t y;
  uint8_t u;
  uint8_t v;
};

// BT.601 video range, as a camera's YUY2.
constexpr std::array<Expected, 5> kColors{{
    {{0, 0, 0}, 16, 128, 128},
    {{255, 255, 255}, 235, 128, 128},
    {{255, 0, 0}, 82, 90, 240},
    {{0, 255, 0}, 144, 54, 34},
    {{0, 0, 255}, 41, 240, 110},
}};

TEST(RgbToI420, ConvertsPrimaries) {
  for (const auto& color : kColors) {
    const Planes planes = Convert(Fill(4, 2, color.rgb), 4, 2);
    for (const uint8_t y : planes.y) {
      EXPECT_EQ(y, color.y);
    }
    for (const uint8_t u : planes.u) {
      EXPECT_EQ(u, color.u);
    }
    for (const uint8_t v : planes.v) {
      EXPECT_EQ(v, color.v);
    }
  }
}

TEST(RgbToI420, AveragesChromaOverEachBlock) {
  // A 2x2 block of red and blue: chroma from their mean, (128, 0, 128).
  const std::vector<uint8_t> rgb{255, 0, 0, 0, 0, 255, 0, 0, 255, 255, 0, 0};
  const Planes planes = Convert(rgb, 2, 2);
  EXPECT_EQ(planes.y, (std::vector<uint8_t>{82, 41, 41, 82}));
  EXPECT_EQ(planes.u, (std::vector<uint8_t>{165}));
  EXPECT_EQ(planes.v, (std::vector<uint8_t>{175}));
}

TEST(RgbToI420, ReadsOnlyThePictureAtOddEdges) {
  // 3x3: the last column and row have chroma from the pixels there are.
  std::vector<uint8_t> rgb = Fill(3, 3, {0, 0, 0});
  for (size_t j = 0; j < 3; ++j) {
    rgb[(j * 3 + 2) * 3] = 255;  // the right column red
  }
  const Planes planes = Convert(rgb, 3, 3);
  EXPECT_EQ(planes.u, (std::vector<uint8_t>{128, 90, 128, 90}));
  EXPECT_EQ(planes.v, (std::vector<uint8_t>{128, 240, 128, 240}));
}

TEST(RgbToI420, KeepsRowStrides) {
  // Rows padded to 8 bytes; the padding must not be read as a pixel.
  const std::vector<uint8_t> rgb{255, 255, 255, 255, 255, 255, 9, 9,
                                 255, 255, 255, 255, 255, 255, 9, 9};
  Planes planes;
  planes.y.assign(2 * 4, 0);  // rows 4 apart
  planes.u.assign(1, 0);
  planes.v.assign(1, 0);
  camera_plugin::RgbToI420(rgb.data(), 8, 2, 2, planes.y.data(), 4,
                           planes.u.data(), 1, planes.v.data(), 1);
  EXPECT_EQ(planes.y, (std::vector<uint8_t>{235, 235, 0, 0, 235, 235, 0, 0}));
  EXPECT_EQ(planes.u[0], 128);
  EXPECT_EQ(planes.v[0], 128);
}

TEST(I420ToNv21, PutsVBeforeU) {
  // 3x3 with padded rows.
  const std::vector<uint8_t> y{1, 2, 3, 99, 4, 5, 6, 99, 7, 8, 9, 99};
  const std::vector<uint8_t> u{10, 11, 99, 12, 13, 99};
  const std::vector<uint8_t> v{20, 21, 22, 23};
  EXPECT_EQ(
      camera_plugin::I420ToNv21({y.data(), u.data(), v.data(), 4, 3, 2}, 3, 3),
      (std::vector<uint8_t>{1, 2, 3, 4, 5, 6, 7, 8, 9, 20, 10, 21, 11, 22, 12,
                            23, 13}));
}

TEST(I420ToBgra, GivesTheColorsBack) {
  for (const auto& [rgb, luma, cb, cr] : kColors) {
    const std::vector<uint8_t> y(8, luma);
    const std::vector<uint8_t> u(2, cb);
    const std::vector<uint8_t> v(2, cr);
    const auto bgra = camera_plugin::I420ToBgra(
        {y.data(), u.data(), v.data(), 4, 2, 2}, 4, 2);
    ASSERT_EQ(bgra.size(), 32U);
    for (size_t i = 0; i < bgra.size(); i += 4) {
      EXPECT_NEAR(bgra[i], rgb[2], 2);
      EXPECT_NEAR(bgra[i + 1], rgb[1], 2);
      EXPECT_NEAR(bgra[i + 2], rgb[0], 2);
      EXPECT_EQ(bgra[i + 3], 255);
    }
  }
}

TEST(I420ToBgra, ReadsEachPixelsChroma) {
  // 3x3, padded: only the last column and row are red.
  const std::vector<uint8_t> y{16, 16, 82, 99, 16, 16, 82, 99, 82, 82, 82, 99};
  const std::vector<uint8_t> u{128, 90, 99, 90, 90, 99};
  const std::vector<uint8_t> v{128, 240, 99, 240, 240, 99};
  const auto bgra =
      camera_plugin::I420ToBgra({y.data(), u.data(), v.data(), 4, 3, 3}, 3, 3);
  ASSERT_EQ(bgra.size(), 36U);
  for (size_t i = 0; i < 9; ++i) {
    const bool red = i % 3 == 2 || i >= 6;
    EXPECT_NEAR(bgra[i * 4], 0, 2) << i;
    EXPECT_NEAR(bgra[i * 4 + 1], 0, 2) << i;
    EXPECT_NEAR(bgra[i * 4 + 2], red ? 255 : 0, 2) << i;
  }
}

}  // namespace
