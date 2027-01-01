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

#include "camera/camera_placement.h"

#include <gtest/gtest.h>

namespace camera_plugin {
namespace {

TEST(PlaceCamera, TakesLibcamerasLocation) {
  EXPECT_EQ(PlaceCamera("front", "").lens_direction, LensDirection::kFront);
  EXPECT_EQ(PlaceCamera("back", "").lens_direction, LensDirection::kBack);
  EXPECT_EQ(PlaceCamera("external", "").lens_direction,
            LensDirection::kExternal);
}

TEST(PlaceCamera, IsExternalWithoutALocation) {
  // A USB camera through V4L2, or anything else libcamera does not place.
  const CameraPlacement placement = PlaceCamera("", "");
  EXPECT_EQ(placement.lens_direction, LensDirection::kExternal);
  EXPECT_EQ(placement.sensor_orientation, 0);
  EXPECT_EQ(PlaceCamera("Front", "").lens_direction, LensDirection::kExternal);
}

TEST(PlaceCamera, TakesLibcamerasRotation) {
  // Counterclockwise there, clockwise here.
  EXPECT_EQ(PlaceCamera("back", "0").sensor_orientation, 0);
  EXPECT_EQ(PlaceCamera("back", "90").sensor_orientation, 270);
  EXPECT_EQ(PlaceCamera("back", "180").sensor_orientation, 180);
  EXPECT_EQ(PlaceCamera("back", "270").sensor_orientation, 90);
}

TEST(PlaceCamera, TakesAnyOtherRotationAsNone) {
  EXPECT_EQ(PlaceCamera("back", "45").sensor_orientation, 0);
  EXPECT_EQ(PlaceCamera("back", "-90").sensor_orientation, 0);
  EXPECT_EQ(PlaceCamera("back", "90x").sensor_orientation, 0);
}

using plugin_common_camera::DeviceOrientation;

TEST(PictureTurn, TurnsNothingOnADesktop) {
  const CameraPlacement usb;
  EXPECT_EQ(PictureTurn(usb, std::nullopt, std::nullopt), 0);
  // A lock with no orientation given is for the one camera_linux reports.
  EXPECT_EQ(PictureTurn(usb, DeviceOrientation::kLandscapeRight, std::nullopt),
            0);
  EXPECT_EQ(PictureTurn(usb, DeviceOrientation::kLandscapeLeft, std::nullopt),
            180);
  // The device's own accelerometer is not the camera's.
  EXPECT_EQ(PictureTurn(usb, std::nullopt, DeviceOrientation::kPortraitDown),
            0);
}

TEST(PictureTurn, TurnsForAPhone) {
  // The PinePhone Pro's cameras.
  const CameraPlacement back = PlaceCamera("back", "270");
  const CameraPlacement front = PlaceCamera("front", "90");
  EXPECT_EQ(PictureTurn(back, std::nullopt, std::nullopt), 270);
  EXPECT_EQ(PictureTurn(front, std::nullopt, std::nullopt), 90);
  EXPECT_EQ(PictureTurn(back, std::nullopt, DeviceOrientation::kLandscapeRight),
            180);
  EXPECT_EQ(
      PictureTurn(front, std::nullopt, DeviceOrientation::kLandscapeRight),
      180);
  // A lock goes over the way it is held.
  EXPECT_EQ(PictureTurn(back, DeviceOrientation::kPortraitUp,
                        DeviceOrientation::kLandscapeRight),
            270);
}

TEST(PictureTurn, LeavesAnUpsideDownSensorToLibcamera) {
  const CameraPlacement tablet = PlaceCamera("back", "180");
  EXPECT_EQ(PictureTurn(tablet, std::nullopt, std::nullopt), 0);
  EXPECT_EQ(PictureTurn(tablet, std::nullopt, DeviceOrientation::kPortraitDown),
            180);
}

TEST(ReportedOrientation, IsTheOneThatTurnsPicturesTheSame) {
  using plugin_common_camera::DeviceOrientation;
  EXPECT_EQ(ReportedOrientation(true, DeviceOrientation::kPortraitUp),
            DeviceOrientation::kPortraitUp);
  EXPECT_EQ(ReportedOrientation(false, DeviceOrientation::kPortraitUp),
            DeviceOrientation::kLandscapeRight);
  for (const char* rotation : {"0", "90", "270"}) {
    for (const char* location : {"front", "back"}) {
      const CameraPlacement placement = PlaceCamera(location, rotation);
      for (const auto held :
           {DeviceOrientation::kPortraitUp, DeviceOrientation::kLandscapeLeft,
            DeviceOrientation::kPortraitDown,
            DeviceOrientation::kLandscapeRight}) {
        const auto reported =
            ReportedOrientation(placement.sensor_orientation % 180 != 0, held);
        EXPECT_EQ(PictureTurn(placement, reported, std::nullopt),
                  PictureTurn(placement, std::nullopt, held));
      }
    }
  }
}

TEST(LensDirectionName, NamesThemAsCameraLinuxReadsThem) {
  EXPECT_STREQ(LensDirectionName(LensDirection::kFront), "front");
  EXPECT_STREQ(LensDirectionName(LensDirection::kBack), "back");
  EXPECT_STREQ(LensDirectionName(LensDirection::kExternal), "external");
}

}  // namespace
}  // namespace camera_plugin
