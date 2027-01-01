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

// Against lists of controls made here: no camera is needed.

#include "sensor_controls.h"

#include <array>

#include <gtest/gtest.h>
#include <libcamera/control_ids.h>

namespace camera_plugin {
namespace {

namespace lc = libcamera::controls;
using libcamera::ControlInfo;
using libcamera::ControlInfoMap;
using libcamera::ControlList;
using libcamera::ControlValue;
using libcamera::Rectangle;

ControlInfoMap::Map Sensor() {
  return {{&lc::AeEnable, ControlInfo(false, true)},
          {&lc::ExposureTime, ControlInfo(100, 66000, 10000)},
          {&lc::AnalogueGain, ControlInfo(1.0F, 16.0F, 1.0F)}};
}

ControlInfoMap Infos(ControlInfoMap::Map map) {
  return {std::move(map), lc::controls};
}

ControlList Applied(SensorControls& controls) {
  ControlList list(lc::controls);
  controls.Apply(list);
  return list;
}

TEST(SensorControls, OffsetsTheTimeBeforeTheGain) {
  const SensorControls::Exposure least{100.0, 1.0};
  const SensorControls::Exposure most{33000.0, 16.0};
  auto e = SensorControls::Offset({10000.0, 2.0}, 1.0, least, most);
  EXPECT_DOUBLE_EQ(e.time, 20000.0);
  EXPECT_DOUBLE_EQ(e.gain, 2.0);
  // The time at its most: the rest in gain.
  e = SensorControls::Offset({33000.0, 2.0}, 1.0, least, most);
  EXPECT_DOUBLE_EQ(e.time, 33000.0);
  EXPECT_DOUBLE_EQ(e.gain, 4.0);
  e = SensorControls::Offset({33000.0, 16.0}, 2.0, least, most);
  EXPECT_DOUBLE_EQ(e.gain, 16.0);
  e = SensorControls::Offset({200.0, 1.0}, -2.0, least, most);
  EXPECT_DOUBLE_EQ(e.time, 100.0);
  EXPECT_DOUBLE_EQ(e.gain, 1.0);
}

TEST(SensorControls, LocksAtTheLastExposure) {
  SensorControls controls;
  controls.Configure(Infos(Sensor()), 33333);
  EXPECT_EQ(Applied(controls).get(lc::AeEnable), true);
  EXPECT_TRUE(controls.TakesOffsets());
  EXPECT_NE(controls.SetOffset(1.0), nullptr);
  controls.Told({10000.0, 2.0});
  EXPECT_EQ(controls.LockExposure(true), nullptr);
  ControlList list = Applied(controls);
  EXPECT_EQ(list.get(lc::AeEnable), false);
  EXPECT_EQ(list.get(lc::ExposureTime), 10000);
  EXPECT_EQ(list.get(lc::AnalogueGain), 2.0F);

  // From the exposure it was locked at, not from the last picture's.
  EXPECT_EQ(controls.SetOffset(1.0), nullptr);
  controls.Told({20000.0, 2.0});
  EXPECT_EQ(controls.LockExposure(true), nullptr);
  list = Applied(controls);
  EXPECT_EQ(list.get(lc::ExposureTime), 20000);

  EXPECT_EQ(controls.LockExposure(false), nullptr);
  list = Applied(controls);
  EXPECT_EQ(list.get(lc::AeEnable), true);
  EXPECT_FALSE(list.contains(lc::ExposureTime.id()));
}

TEST(SensorControls, LocksBeforeTheFirstPicture) {
  SensorControls controls;
  controls.Configure(Infos(Sensor()), std::nullopt);
  EXPECT_EQ(controls.LockExposure(true), nullptr);
  EXPECT_FALSE(Applied(controls).contains(lc::ExposureTime.id()));
  EXPECT_NE(controls.SetOffset(1.0), nullptr);
  controls.Told({5000.0, 1.0});
  EXPECT_EQ(controls.SetOffset(1.0), nullptr);
  EXPECT_EQ(Applied(controls).get(lc::ExposureTime), 10000);
}

TEST(SensorControls, OffsetsAutoExposureWhereItCan) {
  auto map = Sensor();
  map.emplace(&lc::ExposureValue, ControlInfo(-8.0F, 8.0F, 0.0F));
  SensorControls controls;
  controls.Configure(Infos(std::move(map)), 33333);
  EXPECT_EQ(controls.SetOffset(1.0), nullptr);
  EXPECT_EQ(Applied(controls).get(lc::ExposureValue), 1.0F);
  // Locked at an exposure that has the offset already.
  controls.Told({20000.0, 1.0});
  EXPECT_EQ(controls.LockExposure(true), nullptr);
  EXPECT_EQ(Applied(controls).get(lc::ExposureTime), 20000);
  EXPECT_EQ(controls.SetOffset(0.0), nullptr);
  EXPECT_EQ(Applied(controls).get(lc::ExposureTime), 10000);
}

TEST(SensorControls, Focuses) {
  auto map = Sensor();
  const std::array<ControlValue, 3> modes{
      ControlValue(static_cast<int32_t>(lc::AfModeManual)),
      ControlValue(static_cast<int32_t>(lc::AfModeAuto)),
      ControlValue(static_cast<int32_t>(lc::AfModeContinuous))};
  map.emplace(&lc::AfMode, ControlInfo(modes));
  SensorControls controls;
  controls.Configure(Infos(std::move(map)), std::nullopt);
  EXPECT_EQ(Applied(controls).get(lc::AfMode), lc::AfModeContinuous);
  EXPECT_EQ(controls.LockFocus(true), nullptr);
  EXPECT_EQ(Applied(controls).get(lc::AfMode), lc::AfModeManual);
  controls.Reset();
  EXPECT_EQ(Applied(controls).get(lc::AfMode), lc::AfModeContinuous);
}

TEST(SensorControls, ZoomsIntoTheMiddle) {
  ControlInfoMap::Map map;
  // As a Raspberry Pi has it: the default in the pictures' shape.
  map.emplace(&lc::ScalerCrop, ControlInfo(Rectangle(0, 0, 320, 180),
                                           Rectangle(0, 0, 4000, 3000),
                                           Rectangle(0, 375, 4000, 2250)));
  SensorControls controls;
  controls.Configure(Infos(std::move(map)), std::nullopt);
  EXPECT_DOUBLE_EQ(controls.MaxZoom(), 8.0);
  EXPECT_EQ(controls.SetZoom(2.0), nullptr);
  EXPECT_EQ(Applied(controls).get(lc::ScalerCrop),
            Rectangle(1000, 938, 2000, 1125));
}

TEST(SensorControls, LeavesACameraWithoutControlsBe) {
  SensorControls controls;
  controls.Configure(Infos({}), 33333);
  EXPECT_DOUBLE_EQ(controls.MaxZoom(), 1.0);
  EXPECT_FALSE(controls.TakesOffsets());
  EXPECT_NE(controls.LockExposure(true), nullptr);
  EXPECT_EQ(controls.LockExposure(false), nullptr);
  EXPECT_EQ(controls.LockFocus(true), nullptr);
  EXPECT_TRUE(Applied(controls).empty());
}

}  // namespace
}  // namespace camera_plugin
