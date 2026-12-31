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

#include "picture_rgb.h"

#include <vector>

#include <gtest/gtest.h>

namespace camera_plugin {
namespace {

using Rgb = std::array<uint8_t, 3>;

TEST(YuvToRgb, KeepsToTheLimitedRange) {
  EXPECT_EQ(YuvToRgb(16, 128, 128), (Rgb{0, 0, 0}));
  EXPECT_EQ(YuvToRgb(235, 128, 128), (Rgb{255, 255, 255}));
  // Out of range comes out clamped.
  EXPECT_EQ(YuvToRgb(0, 128, 128), (Rgb{0, 0, 0}));
  EXPECT_EQ(YuvToRgb(255, 128, 128), (Rgb{255, 255, 255}));
}

TEST(YuvToRgb, GivesBt601Colors) {
  // The 75% bars of SMPTE RP 219 in BT.601 Y'CbCr: red, green and blue.
  const Rgb red = YuvToRgb(65, 100, 212);
  const Rgb green = YuvToRgb(112, 72, 58);
  const Rgb blue = YuvToRgb(35, 212, 114);
  const auto near = [](const Rgb& got, const Rgb& want) {
    for (size_t i = 0; i < 3; ++i) {
      if (std::abs(got[i] - want[i]) > 2) {
        return false;
      }
    }
    return true;
  };
  EXPECT_TRUE(near(red, {191, 0, 0}));
  EXPECT_TRUE(near(green, {0, 191, 0}));
  EXPECT_TRUE(near(blue, {0, 0, 191}));
}

TEST(PictureToRgb, ReadsYuy2Pairs) {
  // Two pixels across, two rows: Y0 U Y1 V.
  const std::vector<uint8_t> yuy2 = {16, 128, 235, 128,   // black, white
                                     65, 100, 65,  212};  // red, red
  std::vector<uint8_t> rgb(2 * 2 * 3);
  PictureToRgb(CameraFormat::kYuy2, yuy2.data(), 2, 2, rgb.data());
  EXPECT_EQ((Rgb{rgb[0], rgb[1], rgb[2]}), (Rgb{0, 0, 0}));
  EXPECT_EQ((Rgb{rgb[3], rgb[4], rgb[5]}), (Rgb{255, 255, 255}));
  EXPECT_EQ((Rgb{rgb[6], rgb[7], rgb[8]}), YuvToRgb(65, 100, 212));
  EXPECT_EQ((Rgb{rgb[9], rgb[10], rgb[11]}), YuvToRgb(65, 100, 212));
}

TEST(PictureToRgb, ReadsNv12WithAnOddWidth) {
  // 3x3: the Y rows are 3 bytes, the UV rows 4, as CopyNv12 leaves them.
  std::vector<uint8_t> nv12 = {
      16,  50,  100,       // Y row 0
      150, 200, 235,       // Y row 1
      30,  60,  90,        // Y row 2
      100, 212, 72,  58,   // UV row 0: red's, green's
      212, 114, 128, 128,  // UV row 1: blue's, gray's
  };
  std::vector<uint8_t> rgb(3 * 3 * 3);
  PictureToRgb(CameraFormat::kNv12, nv12.data(), 3, 3, rgb.data());
  const auto at = [&rgb](const size_t x, const size_t y) {
    const size_t i = (y * 3 + x) * 3;
    return Rgb{rgb[i], rgb[i + 1], rgb[i + 2]};
  };
  EXPECT_EQ(at(0, 0), YuvToRgb(16, 100, 212));
  EXPECT_EQ(at(1, 1), YuvToRgb(200, 100, 212));
  EXPECT_EQ(at(2, 0), YuvToRgb(100, 72, 58));
  EXPECT_EQ(at(2, 1), YuvToRgb(235, 72, 58));
  EXPECT_EQ(at(0, 2), YuvToRgb(30, 212, 114));
  EXPECT_EQ(at(2, 2), YuvToRgb(90, 128, 128));
}

TEST(PictureToRgb, CopiesRgb) {
  const std::vector<uint8_t> in = {1, 2, 3, 4, 5, 6};
  std::vector<uint8_t> out(6);
  PictureToRgb(CameraFormat::kMjpeg, in.data(), 2, 1, out.data());
  EXPECT_EQ(out, in);
}

TEST(TurnRgb, TurnsCounterclockwise) {
  // 1 2 3
  // 4 5 6
  const auto picture = [](const std::vector<uint8_t>& pixels) {
    std::vector<uint8_t> rgb;
    for (const uint8_t p : pixels) {
      rgb.insert(rgb.end(), {p, static_cast<uint8_t>(p + 10),
                             static_cast<uint8_t>(p + 20)});
    }
    return rgb;
  };
  const auto in = picture({1, 2, 3, 4, 5, 6});
  EXPECT_EQ(TurnRgb(in, 3, 2, 0), in);
  EXPECT_EQ(TurnRgb(in, 3, 2, 90), picture({3, 6, 2, 5, 1, 4}));
  EXPECT_EQ(TurnRgb(in, 3, 2, 180), picture({6, 5, 4, 3, 2, 1}));
  EXPECT_EQ(TurnRgb(in, 3, 2, 270), picture({4, 1, 5, 2, 6, 3}));
}

}  // namespace
}  // namespace camera_plugin
