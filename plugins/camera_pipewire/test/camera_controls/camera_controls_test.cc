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

#include "camera_controls.h"

#include <array>

#include <gtest/gtest.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>

namespace camera_plugin {
namespace {

constexpr ControlRange kBrio{100, 400, 1, 100};

TEST(ReadIntControl, ReadsAStepAndARange) {
  std::array<uint8_t, 1024> buffer{};
  spa_pod_builder b{};
  spa_pod_builder_init(&b, buffer.data(), buffer.size());
  // As PipeWire gives the MX Brio's zoom: default, least, most, step.
  auto* zoom = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(kZoomAbsoluteControl), SPA_PROP_INFO_type,
      SPA_POD_CHOICE_STEP_Int(100, 100, 400, 1), SPA_PROP_INFO_description,
      SPA_POD_String("Zoom, Absolute")));
  const auto control = ReadIntControl(zoom);
  ASSERT_TRUE(control);
  EXPECT_EQ(control->id, kZoomAbsoluteControl);
  EXPECT_EQ(control->range.min, 100);
  EXPECT_EQ(control->range.max, 400);
  EXPECT_EQ(control->range.step, 1);
  EXPECT_EQ(control->range.def, 100);

  auto* range = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(SPA_PROP_brightness), SPA_PROP_INFO_type,
      SPA_POD_CHOICE_RANGE_Int(0, -64, 64)));
  const auto brightness = ReadIntControl(range);
  ASSERT_TRUE(brightness);
  EXPECT_EQ(brightness->range.min, -64);
  EXPECT_EQ(brightness->range.step, 1);
}

TEST(ReadIntControl, SkipsWhatIsNotAnIntegerRange) {
  std::array<uint8_t, 1024> buffer{};
  spa_pod_builder b{};
  spa_pod_builder_init(&b, buffer.data(), buffer.size());
  // The device's path, a menu, a bool, and an object of another type.
  auto* path = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(SPA_PROP_device), SPA_PROP_INFO_type,
      SPA_POD_String("/dev/video0")));
  auto* menu = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(0x19a0901), SPA_PROP_INFO_type,
      SPA_POD_CHOICE_ENUM_Int(3, 3, 1, 3)));
  auto* flag = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(0x19a090c), SPA_PROP_INFO_type, SPA_POD_Bool(true)));
  auto* props = static_cast<const spa_pod*>(
      spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                 SPA_PROP_brightness, SPA_POD_Int(3)));
  EXPECT_FALSE(ReadIntControl(path));
  EXPECT_FALSE(ReadIntControl(menu));
  EXPECT_FALSE(ReadIntControl(flag));
  EXPECT_FALSE(ReadIntControl(props));
  EXPECT_FALSE(ReadIntControl(nullptr));
}

TEST(Zoom, IsTheValueOverTheLeast) {
  EXPECT_DOUBLE_EQ(MaxZoomLevel(kBrio), 4.0);
  EXPECT_EQ(ZoomValue(kBrio, 1.0), 100);
  EXPECT_EQ(ZoomValue(kBrio, 2.5), 250);
  EXPECT_EQ(ZoomValue(kBrio, 4.0), 400);
  EXPECT_EQ(ZoomValue(kBrio, 1.234), 123);
}

TEST(Zoom, KeepsToTheRangeAndTheStep) {
  EXPECT_EQ(ZoomValue(kBrio, 0.5), 100);
  EXPECT_EQ(ZoomValue(kBrio, 9.0), 400);
  // Steps of 10 from 100.
  const ControlRange tens{100, 500, 10, 100};
  EXPECT_DOUBLE_EQ(MaxZoomLevel(tens), 5.0);
  EXPECT_EQ(ZoomValue(tens, 1.234), 120);
  EXPECT_EQ(ZoomValue(tens, 1.26), 130);
}

TEST(Zoom, SpreadsARangeFromZeroOverOneToFour) {
  const ControlRange from_zero{0, 30, 1, 0};
  EXPECT_DOUBLE_EQ(MaxZoomLevel(from_zero), 4.0);
  EXPECT_EQ(ZoomValue(from_zero, 1.0), 0);
  EXPECT_EQ(ZoomValue(from_zero, 2.5), 15);
  EXPECT_EQ(ZoomValue(from_zero, 4.0), 30);
}

TEST(Zoom, IsOneLevelWithoutAControl) {
  const ControlRange none{};
  EXPECT_DOUBLE_EQ(MaxZoomLevel(none), 1.0);
  EXPECT_EQ(ZoomValue(none, 1.0), 0);
}

}  // namespace
}  // namespace camera_plugin
