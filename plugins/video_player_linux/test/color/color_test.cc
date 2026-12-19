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
// the primaries, so a mistake in the matrix cannot be repeated here.  And
// FillColorimetry by what videoconvert then makes of the frames.

#include "dmabuf_import.h"

#include <array>
#include <string>
#include <vector>

#include <gst/video/video.h>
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

// One 8x8 frame of luma |y| and neutral chroma through videoconvert, with its
// caps filled in as the player does.  Returns the first |n| bytes at |at|.
std::vector<int> Converted(const std::string& format,
                           const std::string& colorimetry,
                           const std::string& to,
                           guint8 y,
                           size_t at,
                           size_t n) {
  GstCaps* caps = gst_caps_from_string(
      ("video/x-raw,width=8,height=8,framerate=30/1,format=" + format +
       ",colorimetry=(string)" + colorimetry)
          .c_str());
  GstVideoInfo info;
  EXPECT_TRUE(gst_video_info_from_caps(&info, caps));
  GstVideoColorimetry color{};
  if (video_player_linux::dmabuf_import::FillColorimetry(caps, color)) {
    gchar* text = gst_video_colorimetry_to_string(&color);
    gst_caps_set_simple(caps, "colorimetry", G_TYPE_STRING, text, nullptr);
    g_free(text);
  }
  GstBuffer* buffer = gst_buffer_new_allocate(nullptr, info.size, nullptr);
  gst_buffer_memset(buffer, 0, 128, info.size);
  gst_buffer_memset(buffer, 0, y, 64);
  GstSample* in = gst_sample_new(buffer, caps, nullptr, nullptr);
  GstCaps* out_caps =
      to == "NV12" ? video_player_linux::dmabuf_import::YuvCaps(caps, "NV12")
                   : gst_caps_from_string(("video/x-raw,format=" + to).c_str());
  GstSample* out =
      gst_video_convert_sample(in, out_caps, 5 * GST_SECOND, nullptr);
  std::vector<int> bytes;
  if (out) {
    std::vector<guint8> raw(n);
    gst_buffer_extract(gst_sample_get_buffer(out), at, raw.data(), n);
    bytes.assign(raw.begin(), raw.end());
    gst_sample_unref(out);
  }
  gst_caps_unref(out_caps);
  gst_sample_unref(in);
  gst_buffer_unref(buffer);
  gst_caps_unref(caps);
  return bytes;
}

class Untagged : public testing::TestWithParam<const char*> {
 protected:
  static void SetUpTestSuite() { gst_init(nullptr, nullptr); }
};

TEST_P(Untagged, GrayStaysGray) {
  const std::vector<int> neutral(8, 128);
  for (const int y : {0, 16, 200, 255}) {
    const auto level = static_cast<guint8>(y);
    EXPECT_EQ(Converted("GRAY8", GetParam(), "NV12", level, 64, 8), neutral);
    // As is, whatever the range.
    EXPECT_EQ(Converted("GRAY8", GetParam(), "NV12", level, 0, 8),
              std::vector<int>(8, y));
    EXPECT_EQ(Converted("GRAY8", GetParam(), "RGBA", level, 0, 3),
              std::vector<int>(3, y));
  }
}

// FFV1 and AV1 decoders send the first; the rest have primaries or no range.
INSTANTIATE_TEST_SUITE_P(Colorimetry,
                         Untagged,
                         testing::Values("1:0:0:0", "0:0:0:0", "1:0:5:1"));

TEST(UntaggedYuv, KeepsItsRange) {
  gst_init(nullptr, nullptr);
  EXPECT_EQ(Converted("I420", "1:0:0:0", "RGBA", 16, 0, 3),
            std::vector<int>(3, 16));
  EXPECT_EQ(Converted("I420", "2:0:0:0", "RGBA", 16, 0, 3),
            std::vector<int>(3, 0));
  EXPECT_EQ(Converted("I420", "0:0:0:0", "RGBA", 16, 0, 3),
            std::vector<int>(3, 0));
}

// FillColorimetry's answer for |caps| as text, empty if it had none.
std::string Filled(const char* caps_text) {
  GstCaps* caps = gst_caps_from_string(caps_text);
  GstVideoColorimetry color{};
  std::string result;
  if (video_player_linux::dmabuf_import::FillColorimetry(caps, color)) {
    gchar* text = gst_video_colorimetry_to_string(&color);
    result = text;
    g_free(text);
  }
  gst_caps_unref(caps);
  return result;
}

TEST(YuvCaps, GrayKeepsItsRange) {
  gst_init(nullptr, nullptr);
  const auto asked = [](const std::string& rest) {
    GstCaps* caps = gst_caps_from_string(
        ("video/x-raw,width=64,height=64,format=" + rest).c_str());
    GstCaps* yuv = video_player_linux::dmabuf_import::YuvCaps(caps, "NV12");
    const gchar* text =
        gst_structure_get_string(gst_caps_get_structure(yuv, 0), "colorimetry");
    const std::string result = text ? text : "";
    gst_caps_unref(yuv);
    gst_caps_unref(caps);
    return result;
  };
  EXPECT_EQ(asked("GRAY8"), "1:4:0:0");
  EXPECT_EQ(asked("GRAY8,colorimetry=(string)1:4:0:0"), "1:4:0:0");
  EXPECT_EQ(asked("GRAY16_LE,colorimetry=(string)2:4:0:0"), "2:4:0:0");
  EXPECT_EQ(asked("I420,colorimetry=(string)1:4:0:0"), "");
}

TEST(FillColorimetry, FillsOnlyWhatIsMissing) {
  gst_init(nullptr, nullptr);
  const std::string sd = "video/x-raw,width=640,height=360,format=";
  const std::string hd = "video/x-raw,width=1920,height=1080,format=";
  EXPECT_EQ(Filled((sd + "NV12,colorimetry=bt709").c_str()), "");
  EXPECT_EQ(Filled((sd + "NV12").c_str()), "");
  EXPECT_EQ(Filled((sd + "GRAY8").c_str()), "");
  EXPECT_EQ(Filled((sd + "RGBA,colorimetry=(string)1:0:0:0").c_str()), "");
  EXPECT_EQ(Filled((sd + "NV12,colorimetry=(string)1:0:0:0").c_str()),
            "1:4:0:0");
  EXPECT_EQ(Filled((hd + "NV12,colorimetry=(string)1:0:0:0").c_str()),
            "1:3:0:0");
  EXPECT_EQ(Filled((hd + "NV12,colorimetry=(string)0:3:5:1").c_str()), "bt709");
}

}  // namespace
