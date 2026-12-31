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
#include "device_orientation.h"
#include "exposure_settler.h"
#include "flash_led.h"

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

TEST(Picture, IsDarkOnlyWithTheGainRaised) {
  // As a PinePhone Pro settled in good light.
  EXPECT_FALSE(IsDark(47.9, 1.0));
  EXPECT_TRUE(IsDark(20.0, 16.0));
  EXPECT_FALSE(IsDark(120.0, 16.0));
  // Without a gain, by the brightness falling short.
  EXPECT_TRUE(IsDark(20.0, std::nullopt));
  EXPECT_FALSE(IsDark(47.9, std::nullopt));
  EXPECT_FALSE(IsDark(120.0, std::nullopt));
}

TEST(Exposure, SettlesOnceBrightnessAndExposureHold) {
  ExposureSettler settler;
  // Swinging, as a PinePhone Pro's front camera does at first.
  for (const double luma : {40.0, 61.0, 34.8, 28.4, 41.6, 84.8, 56.2, 43.1}) {
    EXPECT_FALSE(settler.Add(luma, 33271.0));
  }
  for (size_t i = 1; i < ExposureSettler::kFrames; ++i) {
    EXPECT_FALSE(settler.Add(51.8, 53000.0));
  }
  EXPECT_TRUE(settler.Add(52.0, 53100.0));
  EXPECT_FALSE(settler.Add(60.0, 53100.0));
}

TEST(Exposure, IsNotFooledByBrightnessAlone) {
  ExposureSettler settler;
  for (int i = 0; i < 12; ++i) {
    EXPECT_FALSE(settler.Add(50.0, i % 2 == 0 ? 10000.0 : 80000.0));
  }
}

TEST(Exposure, SettlesWithoutAnExposureAndInTheDark) {
  ExposureSettler settler;
  bool settled = false;
  for (size_t i = 0; i < ExposureSettler::kFrames; ++i) {
    settled = settler.Add(i % 2 == 0 ? 2.0 : 2.8, std::nullopt);
  }
  EXPECT_TRUE(settled);
}

TEST(Orientation, NamesRoundTrip) {
  for (const auto o :
       {DeviceOrientation::kPortraitUp, DeviceOrientation::kLandscapeLeft,
        DeviceOrientation::kPortraitDown, DeviceOrientation::kLandscapeRight}) {
    EXPECT_EQ(ParseDeviceOrientation(DeviceOrientationName(o)), o);
  }
  EXPECT_FALSE(ParseDeviceOrientation("sideways"));
}

TEST(Orientation, TurnsPicturesForTheDevice) {
  using O = DeviceOrientation;
  // A back camera mounted a quarter turned, held upright: its rotation.
  EXPECT_EQ(PictureRotation(90, false, O::kPortraitUp), 90);
  // Held turned a quarter clockwise (landscapeRight): the view turned a
  // quarter counterclockwise.
  EXPECT_EQ(PictureRotation(90, false, O::kLandscapeRight), 0);
  EXPECT_EQ(PictureRotation(90, false, O::kLandscapeLeft), 180);
  EXPECT_EQ(PictureRotation(90, false, O::kPortraitDown), 270);
  // As camera_android has it: a back camera of sensor orientation 90 (a
  // rotation of 270) in landscapeLeft needs no turn.
  EXPECT_EQ(PictureRotation(270, false, O::kLandscapeLeft), 0);
  // A front camera faces the other way.
  EXPECT_EQ(PictureRotation(90, true, O::kLandscapeLeft), 0);
  EXPECT_EQ(PictureRotation(90, true, O::kLandscapeRight), 180);
  EXPECT_EQ(PictureRotation(0, true, O::kPortraitUp), 0);
  // The platform interface's sensor orientation turns the other way.
  EXPECT_EQ(SensorOrientation(90), 270);
  EXPECT_EQ(SensorOrientation(0), 0);
  EXPECT_EQ(SensorOrientation(270), 90);
}

TEST(Orientation, ReadsTheSensorProxy) {
  EXPECT_EQ(ParseSensorOrientation("normal"), DeviceOrientation::kPortraitUp);
  // Its left edge up: the device turned a quarter clockwise.
  EXPECT_EQ(ParseSensorOrientation("left-up"),
            DeviceOrientation::kLandscapeRight);
  EXPECT_EQ(ParseSensorOrientation("right-up"),
            DeviceOrientation::kLandscapeLeft);
  EXPECT_EQ(ParseSensorOrientation("bottom-up"),
            DeviceOrientation::kPortraitDown);
  EXPECT_FALSE(ParseSensorOrientation("undefined"));
}

class FlashLedTest : public ::testing::Test {
 protected:
  void SetUp() override {
    leds_ = std::filesystem::temp_directory_path() /
            ("camera_flash_test_" + std::to_string(::getpid()));
    std::filesystem::create_directories(leds_);
    unsetenv("CAMERA_FLASH_LED");
  }
  void TearDown() override {
    std::filesystem::remove_all(leds_);
    unsetenv("CAMERA_FLASH_LED");
  }
  void AddLed(const std::string& name, const int max) {
    std::filesystem::create_directories(leds_ / name);
    std::ofstream(leds_ / name / "max_brightness") << max << '\n';
    std::ofstream(leds_ / name / "brightness") << 0 << '\n';
  }
  [[nodiscard]] int Brightness(const std::string& name) const {
    std::ifstream in(leds_ / name / "brightness");
    int value = -1;
    in >> value;
    return value;
  }
  std::filesystem::path leds_;
};

TEST_F(FlashLedTest, FindsTheFlashAndLightsIt) {
  AddLed("input0::capslock", 1);
  AddLed("white:flash", 1);
  const auto led = FlashLed::Find(leds_);
  ASSERT_TRUE(led);
  EXPECT_EQ(led->path().filename(), "white:flash");
  EXPECT_TRUE(led->Set(true));
  EXPECT_EQ(Brightness("white:flash"), 1);
  EXPECT_TRUE(led->Set(false));
  EXPECT_EQ(Brightness("white:flash"), 0);
}

TEST_F(FlashLedTest, TakesTheOneNamedOrNone) {
  AddLed("white:flash", 1);
  AddLed("torch:custom", 255);
  setenv("CAMERA_FLASH_LED", "torch:custom", 1);
  const auto led = FlashLed::Find(leds_);
  ASSERT_TRUE(led);
  EXPECT_TRUE(led->Set(true));
  EXPECT_EQ(Brightness("torch:custom"), 255);
  setenv("CAMERA_FLASH_LED", "none", 1);
  EXPECT_FALSE(FlashLed::Find(leds_));
}

TEST_F(FlashLedTest, IsNotThereWithoutAFlash) {
  AddLed("input0::capslock", 1);
  EXPECT_FALSE(FlashLed::Find(leds_));
  EXPECT_FALSE(FlashLed::Find(leds_ / "missing"));
}

}  // namespace
}  // namespace camera_plugin
