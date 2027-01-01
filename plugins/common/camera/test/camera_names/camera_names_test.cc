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

#include "camera/camera_names.h"

#include <gtest/gtest.h>

namespace camera_plugin {
namespace {

std::vector<std::string> Names(const std::vector<CameraNode>& cameras) {
  std::vector<std::string> names;
  for (const NamedCamera& camera : NameCameras(cameras)) {
    names.push_back(camera.name);
  }
  return names;
}

TEST(NameCameras, GivesEachItsDescription) {
  EXPECT_EQ(
      Names({{89, "v4l2_input.pci-0000_0c_00.3-usb-0_3_1.0", "MX Brio (V4L2)"},
             {149, "v4l2_input.pci-0000_0c_00.3-usb-0_4_1.0",
              "C270 HD WEBCAM (V4L2)"}}),
      (std::vector<std::string>{"MX Brio (V4L2)", "C270 HD WEBCAM (V4L2)"}));
}

TEST(NameCameras, NumbersCamerasThatShareADescriptionByWhereTheyArePlugged) {
  // Listed in the other order, and with node numbers the other way round:
  // the port decides.
  const std::vector<CameraNode> cameras{
      {90, "v4l2_input.usb-0_4_1.0", "C270 (V4L2)"},
      {120, "v4l2_input.usb-0_2_1.0", "C270 (V4L2)"},
      {70, "v4l2_input.usb-0_3_1.0", "C270 (V4L2)"},
  };
  EXPECT_EQ(Names(cameras),
            (std::vector<std::string>{"C270 (V4L2) (3)", "C270 (V4L2)",
                                      "C270 (V4L2) (2)"}));
  // Plugged in again at the same place, with a new node number.
  std::vector<CameraNode> again = cameras;
  again[1].id = 200;
  EXPECT_EQ(Names(again), Names(cameras));
}

TEST(NameCameras, FallsBackToTheNodeNameOrNumber) {
  EXPECT_EQ(Names({{5, "v4l2_input.usb-0_1_1.0", ""}, {6, "", ""}}),
            (std::vector<std::string>{"v4l2_input.usb-0_1_1.0", "6"}));
}

TEST(FindCamera, FindsANameItGave) {
  const std::vector<CameraNode> cameras{
      {90, "v4l2_input.usb-0_4_1.0", "C270 (V4L2)"},
      {120, "v4l2_input.usb-0_2_1.0", "C270 (V4L2)"},
  };
  EXPECT_EQ(FindCamera(cameras, "C270 (V4L2)"), 120u);
  EXPECT_EQ(FindCamera(cameras, "C270 (V4L2) (2)"), 90u);
  EXPECT_EQ(FindCamera(cameras, "C270 (V4L2) (3)"), std::nullopt);
}

TEST(FindCamera, TakesANodeNumberAsBefore) {
  const std::vector<CameraNode> cameras{
      {89, "v4l2_input.usb-0_3_1.0", "MX Brio (V4L2)"}};
  EXPECT_EQ(FindCamera(cameras, "89"), 89u);
  EXPECT_EQ(FindCamera(cameras, "90"), std::nullopt);
  EXPECT_EQ(FindCamera(cameras, "89x"), std::nullopt);
  EXPECT_EQ(FindCamera(cameras, ""), std::nullopt);
}

}  // namespace
}  // namespace camera_plugin
