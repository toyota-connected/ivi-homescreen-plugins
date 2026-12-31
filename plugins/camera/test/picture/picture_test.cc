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

#include "picture.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <jpeglib.h>

namespace camera_plugin {
namespace {

// A |w| by |h| picture, dark on its left half and bright on its right.
StillFrame HalfBright(const uint32_t w, const uint32_t h) {
  StillFrame frame;
  frame.width = w;
  frame.height = h;
  frame.y.resize(static_cast<size_t>(w) * h);
  frame.uv.assign(static_cast<size_t>(w) * (h / 2), 128);
  for (uint32_t y = 0; y < h; ++y) {
    for (uint32_t x = 0; x < w; ++x) {
      frame.y[static_cast<size_t>(y) * w + x] = x < w / 2 ? 16 : 235;
    }
  }
  return frame;
}

struct Decoded {
  uint32_t width{};
  uint32_t height{};
  std::vector<uint8_t> gray;
  [[nodiscard]] uint8_t at(const uint32_t x, const uint32_t y) const {
    return gray[static_cast<size_t>(y) * width + x];
  }
};

// Writes |frame| turned |rotation| and reads it back as grayscale.
Decoded RoundTrip(const StillFrame& frame, const int rotation) {
  Decoded decoded;
  std::FILE* file = std::tmpfile();
  std::string error;
  EXPECT_TRUE(WritePictureJpeg(file, frame, rotation, 95, &error)) << error;
  std::rewind(file);
  jpeg_decompress_struct cinfo{};
  jpeg_error_mgr err{};
  cinfo.err = jpeg_std_error(&err);
  jpeg_create_decompress(&cinfo);
  jpeg_stdio_src(&cinfo, file);
  jpeg_read_header(&cinfo, TRUE);
  cinfo.out_color_space = JCS_GRAYSCALE;
  jpeg_start_decompress(&cinfo);
  decoded.width = cinfo.output_width;
  decoded.height = cinfo.output_height;
  decoded.gray.resize(static_cast<size_t>(decoded.width) * decoded.height);
  while (cinfo.output_scanline < cinfo.output_height) {
    JSAMPROW row =
        &decoded
             .gray[static_cast<size_t>(cinfo.output_scanline) * decoded.width];
    jpeg_read_scanlines(&cinfo, &row, 1);
  }
  jpeg_finish_decompress(&cinfo);
  jpeg_destroy_decompress(&cinfo);
  std::fclose(file);
  return decoded;
}

TEST(Picture, TurnsCounterclockwise) {
  const StillFrame frame = HalfBright(64, 32);
  const Decoded none = RoundTrip(frame, 0);
  EXPECT_EQ(none.width, 64U);
  EXPECT_EQ(none.height, 32U);
  EXPECT_LT(none.at(8, 16), 64);
  EXPECT_GT(none.at(56, 16), 192);
  // A quarter counterclockwise: the bright right goes to the top.
  const Decoded quarter = RoundTrip(frame, 90);
  EXPECT_EQ(quarter.width, 32U);
  EXPECT_EQ(quarter.height, 64U);
  EXPECT_GT(quarter.at(16, 8), 192);
  EXPECT_LT(quarter.at(16, 56), 64);
  const Decoded half = RoundTrip(frame, 180);
  EXPECT_GT(half.at(8, 16), 192);
  EXPECT_LT(half.at(56, 16), 64);
  // Three quarters: the bright right goes to the bottom.
  const Decoded three = RoundTrip(frame, 270);
  EXPECT_EQ(three.width, 32U);
  EXPECT_LT(three.at(16, 8), 64);
  EXPECT_GT(three.at(16, 56), 192);
}

TEST(Picture, SpreadsALimitedRange) {
  StillFrame frame = HalfBright(16, 16);
  const Decoded limited = RoundTrip(frame, 0);
  EXPECT_LE(limited.at(2, 8), 2);
  EXPECT_GE(limited.at(13, 8), 253);
  frame.full_range = true;
  const Decoded full = RoundTrip(frame, 0);
  EXPECT_NEAR(full.at(2, 8), 16, 2);
  EXPECT_NEAR(full.at(13, 8), 235, 2);
}

TEST(Picture, RefusesAnEmptyPicture) {
  std::FILE* file = std::tmpfile();
  std::string error;
  EXPECT_FALSE(WritePictureJpeg(file, StillFrame{}, 0, 90, &error));
  EXPECT_FALSE(error.empty());
  std::fclose(file);
}

TEST(Picture, MeasuresLuma) {
  EXPECT_DOUBLE_EQ(LumaMean(HalfBright(4, 2)), (16.0 + 235.0) / 2);
  EXPECT_DOUBLE_EQ(LumaMean(StillFrame{}), 0.0);
}

}  // namespace
}  // namespace camera_plugin
