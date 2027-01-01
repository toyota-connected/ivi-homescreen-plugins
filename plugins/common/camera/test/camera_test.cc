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

#include "camera/device_orientation.h"
#include "camera/exposure.h"
#include "camera/flash_led.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace plugin_common_camera {
namespace {

TEST(Exposure, SamplesLuma) {
  // Two pixels are sampled, x 0 and 8, of two bytes each.
  std::vector<uint8_t> yuyv(32, 128);
  yuyv[0] = 10;
  yuyv[16] = 30;
  EXPECT_DOUBLE_EQ(SampleLuma(yuyv.data(), 32, 2, 16, 1), 20.0);
  EXPECT_DOUBLE_EQ(SampleLuma(yuyv.data(), 32, 2, 0, 0), 0.0);
}

TEST(Exposure, IsDarkOnlyWithTheGainRaised) {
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

TEST(Exposure, DoesNotSettleWashedOutWithoutAnExposure) {
  ExposureSettler unknown;
  ExposureSettler known;
  for (size_t i = 0; i < 3 * ExposureSettler::kFrames; ++i) {
    EXPECT_FALSE(unknown.Add(228.0, std::nullopt));
    EXPECT_EQ(known.Add(228.0, 100.0), i + 1 >= ExposureSettler::kFrames);
  }
  // It settles once the exposure has come down.
  for (size_t i = 1; i < ExposureSettler::kFrames; ++i) {
    EXPECT_FALSE(unknown.Add(80.0, std::nullopt));
  }
  EXPECT_TRUE(unknown.Add(80.0, std::nullopt));
}

TEST(Exposure, DoesNotSettleOverexposedWithTheGainRaised) {
  // As a PinePhone Pro's back camera is when the flash is lit in the dark.
  ExposureSettler settler;
  for (size_t i = 0; i < 4 * ExposureSettler::kFrames; ++i) {
    EXPECT_FALSE(settler.Add(195.0, 527520.0, 16.0));
  }
  for (size_t i = 1; i < ExposureSettler::kFrames; ++i) {
    EXPECT_FALSE(settler.Add(52.0, 18900.0, 1.0));
  }
  EXPECT_TRUE(settler.Add(52.0, 18900.0, 1.0));
  // A bright scene, with nothing left to take away.
  ExposureSettler bright;
  bool settled = false;
  for (size_t i = 0; i < ExposureSettler::kFrames; ++i) {
    settled = bright.Add(195.0, 100.0, 1.0);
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
}  // namespace plugin_common_camera
