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

#include "nv12.h"

#include <vector>

#include <gtest/gtest.h>

namespace camera_plugin {
namespace {

// A 5 by 3 picture: odd both ways, so 3 pairs of U and V in each of 2 rows.
constexpr int kWidth = 5;
constexpr int kHeight = 3;

// Where byte |column| of row |row| is, in rows of |stride| bytes.
size_t At(const int row, const int stride, const int column) {
  return static_cast<size_t>(row) * static_cast<size_t>(stride) +
         static_cast<size_t>(column);
}

// Y is 10 + the pixel's index; U is 100 + the pair's, V 200 + it.  Rows are
// |stride| bytes apart, the padding 0xEE.
std::vector<uint8_t> OnePlane(const int stride) {
  std::vector<uint8_t> data(static_cast<size_t>(stride) * (kHeight + 2), 0xEE);
  for (int r = 0; r < kHeight; ++r) {
    for (int x = 0; x < kWidth; ++x) {
      data[At(r, stride, x)] = static_cast<uint8_t>(10 + r * kWidth + x);
    }
  }
  for (int r = 0; r < 2; ++r) {
    for (int i = 0; i < 3; ++i) {
      const size_t at = At(kHeight + r, stride, i * 2);
      data[at] = static_cast<uint8_t>(100 + r * 3 + i);
      data[at + 1] = static_cast<uint8_t>(200 + r * 3 + i);
    }
  }
  return data;
}

TEST(FindNv12Planes, FindsTheUvRowsAfterTheYRows) {
  const auto data = OnePlane(8);
  const auto picture = FindNv12Planes({data.data(), data.size(), 8},
                                      std::nullopt, kWidth, kHeight);
  ASSERT_TRUE(picture);
  EXPECT_EQ(picture->uv.data, data.data() + 8 * kHeight);
  EXPECT_EQ(picture->uv.stride, 8);
}

TEST(FindNv12Planes, TakesAStrideOf0AsTheWidth) {
  const auto data = OnePlane(kWidth + 1);
  // Rows of 5 bytes of Y and 6 of UV cannot be both 5 apart: too small.
  EXPECT_FALSE(
      FindNv12Planes({data.data(), 15 + 10, 0}, std::nullopt, kWidth, kHeight));
  std::vector<uint8_t> even(4 * 2 + 4 * 1, 0);
  const auto picture =
      FindNv12Planes({even.data(), even.size(), 0}, std::nullopt, 4, 2);
  ASSERT_TRUE(picture);
  EXPECT_EQ(picture->y.stride, 4);
  EXPECT_EQ(picture->uv.data, even.data() + 8);
}

TEST(FindNv12Planes, TakesASecondPlane) {
  const auto data = OnePlane(8);
  const Plane uv{data.data() + 8 * kHeight, 8 * 2, 8};
  const auto picture =
      FindNv12Planes({data.data(), 8 * kHeight, 8}, uv, kWidth, kHeight);
  ASSERT_TRUE(picture);
  EXPECT_EQ(picture->uv.data, uv.data);
}

TEST(FindNv12Planes, RefusesWhatIsTooSmall) {
  const auto data = OnePlane(8);
  // The last row need not be padded: 8 * 4 + 6 bytes is enough.
  EXPECT_TRUE(FindNv12Planes({data.data(), 8 * 4 + 6, 8}, std::nullopt, kWidth,
                             kHeight));
  EXPECT_FALSE(FindNv12Planes({data.data(), 8 * 4 + 5, 8}, std::nullopt, kWidth,
                              kHeight));
  // Rows shorter than the picture.
  EXPECT_FALSE(FindNv12Planes({data.data(), data.size(), 4}, std::nullopt,
                              kWidth, kHeight));
  EXPECT_FALSE(
      FindNv12Planes({nullptr, data.size(), 8}, std::nullopt, kWidth, kHeight));
  EXPECT_FALSE(
      FindNv12Planes({data.data(), data.size(), 8}, std::nullopt, 0, kHeight));
  const Plane small_uv{data.data(), 8, 8};
  EXPECT_FALSE(
      FindNv12Planes({data.data(), data.size(), 8}, small_uv, kWidth, kHeight));
}

TEST(CopyNv12, DropsThePadding) {
  const auto data = OnePlane(8);
  const auto picture = FindNv12Planes({data.data(), data.size(), 8},
                                      std::nullopt, kWidth, kHeight);
  ASSERT_TRUE(picture);
  ASSERT_EQ(Nv12Bytes(kWidth, kHeight), 15U + 12U);
  std::vector<uint8_t> out(Nv12Bytes(kWidth, kHeight), 0);
  CopyNv12(*picture, kWidth, kHeight, out.data());
  for (int i = 0; i < 15; ++i) {
    EXPECT_EQ(out[static_cast<size_t>(i)], 10 + i) << i;
  }
  const std::vector<uint8_t> uv(out.begin() + 15, out.end());
  EXPECT_EQ(uv, (std::vector<uint8_t>{100, 200, 101, 201, 102, 202, 103, 203,
                                      104, 204, 105, 205}));
}

TEST(Nv12ToI420, SplitsUAndV) {
  const auto data = OnePlane(8);
  const auto picture = FindNv12Planes({data.data(), data.size(), 8},
                                      std::nullopt, kWidth, kHeight);
  ASSERT_TRUE(picture);
  std::vector<uint8_t> y(15);
  std::vector<uint8_t> u(6);
  std::vector<uint8_t> v(6);
  Nv12ToI420(*picture, kWidth, kHeight, y.data(), kWidth, u.data(), 3, v.data(),
             3);
  for (int i = 0; i < 15; ++i) {
    EXPECT_EQ(y[static_cast<size_t>(i)], 10 + i) << i;
  }
  EXPECT_EQ(u, (std::vector<uint8_t>{100, 101, 102, 103, 104, 105}));
  EXPECT_EQ(v, (std::vector<uint8_t>{200, 201, 202, 203, 204, 205}));
}

}  // namespace
}  // namespace camera_plugin
