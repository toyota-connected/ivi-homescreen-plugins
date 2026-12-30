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
#include <vector>

#include <gtest/gtest.h>
#include <spa/param/props.h>
#include <spa/pod/builder.h>

namespace camera_plugin {
namespace {

constexpr ControlRange kBrio{100, 400, 1, 100};

TEST(ReadControl, ReadsAStepAndARange) {
  std::array<uint8_t, 1024> buffer{};
  spa_pod_builder b{};
  spa_pod_builder_init(&b, buffer.data(), buffer.size());
  // As PipeWire gives the MX Brio's zoom: default, least, most, step.
  auto* zoom = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(kZoomAbsoluteControl), SPA_PROP_INFO_type,
      SPA_POD_CHOICE_STEP_Int(100, 100, 400, 1), SPA_PROP_INFO_description,
      SPA_POD_String("Zoom, Absolute")));
  const auto control = ReadControl(zoom);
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
  const auto brightness = ReadControl(range);
  ASSERT_TRUE(brightness);
  EXPECT_EQ(brightness->range.min, -64);
  EXPECT_EQ(brightness->range.step, 1);
}

TEST(ReadControl, ReadsMenusAndBools) {
  std::array<uint8_t, 1024> buffer{};
  spa_pod_builder b{};
  spa_pod_builder_init(&b, buffer.data(), buffer.size());
  // As PipeWire gives a V4L2 menu: the default, and the values in the labels.
  spa_pod_frame object{};
  spa_pod_frame labels{};
  spa_pod_builder_push_object(&b, &object, SPA_TYPE_OBJECT_PropInfo,
                              SPA_PARAM_PropInfo);
  spa_pod_builder_add(&b, SPA_PROP_INFO_id, SPA_POD_Id(kAutoExposureControl),
                      SPA_PROP_INFO_type, SPA_POD_Int(3), nullptr);
  spa_pod_builder_prop(&b, SPA_PROP_INFO_labels, 0);
  spa_pod_builder_push_struct(&b, &labels);
  spa_pod_builder_add(&b, SPA_POD_Int(1), SPA_POD_String("Manual Mode"),
                      SPA_POD_Int(3), SPA_POD_String("Aperture Priority Mode"),
                      nullptr);
  spa_pod_builder_pop(&b, &labels);
  auto* menu = static_cast<const spa_pod*>(spa_pod_builder_pop(&b, &object));
  const auto exposure = ReadControl(menu);
  ASSERT_TRUE(exposure);
  EXPECT_EQ(exposure->kind, Control::Kind::kMenu);
  EXPECT_EQ(exposure->menu, (std::vector<int32_t>{1, 3}));
  EXPECT_EQ(exposure->range.def, 3);
  EXPECT_EQ(AutoExposureMode(*exposure), kExposureAperturePriority);
  EXPECT_EQ(ManualExposureMode(*exposure), kExposureManual);

  auto* choices = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(kAutoExposureControl), SPA_PROP_INFO_type,
      SPA_POD_CHOICE_ENUM_Int(3, 0, 0, 2)));
  const auto shutter = ReadControl(choices);
  ASSERT_TRUE(shutter);
  EXPECT_EQ(shutter->kind, Control::Kind::kMenu);
  EXPECT_EQ(AutoExposureMode(*shutter), kExposureAuto);
  EXPECT_FALSE(ManualExposureMode(*shutter));

  // As PipeWire gives the MX Brio's autofocus.
  auto* flag = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(kAutoFocusControl), SPA_PROP_INFO_type,
      SPA_POD_CHOICE_Bool(true)));
  const auto focus = ReadControl(flag);
  ASSERT_TRUE(focus);
  EXPECT_EQ(focus->kind, Control::Kind::kBool);
  EXPECT_EQ(focus->range.def, 1);

  const std::vector<Control> all{*exposure, *focus};
  EXPECT_EQ(FindControl(all, kAutoFocusControl, Control::Kind::kBool), &all[1]);
  EXPECT_EQ(FindControl(all, kAutoFocusControl, Control::Kind::kRange),
            nullptr);
  EXPECT_EQ(FindControl(all, kZoomAbsoluteControl, Control::Kind::kRange),
            nullptr);
}

TEST(ReadControl, SkipsWhatItCannotTake) {
  std::array<uint8_t, 1024> buffer{};
  spa_pod_builder b{};
  spa_pod_builder_init(&b, buffer.data(), buffer.size());
  // The device's path, an integer without a range or labels, and an object
  // of another type.
  auto* path = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(SPA_PROP_device), SPA_PROP_INFO_type,
      SPA_POD_String("/dev/video0")));
  auto* plain = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_PropInfo, SPA_PARAM_PropInfo, SPA_PROP_INFO_id,
      SPA_POD_Id(0x1980918), SPA_PROP_INFO_type, SPA_POD_Int(2)));
  auto* props = static_cast<const spa_pod*>(
      spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props,
                                 SPA_PROP_brightness, SPA_POD_Int(3)));
  EXPECT_FALSE(ReadControl(path));
  EXPECT_FALSE(ReadControl(plain));
  EXPECT_FALSE(ReadControl(props));
  EXPECT_FALSE(ReadControl(nullptr));
}

TEST(ReadControlValues, ReadsIntsAndBools) {
  std::array<uint8_t, 1024> buffer{};
  spa_pod_builder b{};
  spa_pod_builder_init(&b, buffer.data(), buffer.size());
  auto* props = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Props, SPA_PARAM_Props, SPA_PROP_exposure,
      SPA_POD_Int(156), kAutoFocusControl, SPA_POD_Bool(true), SPA_PROP_device,
      SPA_POD_String("/dev/video0")));
  const auto values = ReadControlValues(props);
  EXPECT_EQ(values.size(), 2U);
  EXPECT_EQ(values.at(kExposureControl), 156);
  EXPECT_EQ(values.at(kAutoFocusControl), 1);
  EXPECT_TRUE(ReadControlValues(nullptr).empty());
}

TEST(Exposure, OffsetsScaleTheLockedTime) {
  // As the MX Brio's exposure time.
  const ControlRange brio{3, 2047, 1, 156};
  EXPECT_EQ(ExposureValue(brio, 156, 0.0), 156);
  EXPECT_EQ(ExposureValue(brio, 156, 1.0), 312);
  EXPECT_EQ(ExposureValue(brio, 156, -2.0), 39);
  EXPECT_EQ(ExposureValue(brio, 156, 1.0 / 3.0), 197);
  // Kept in range.
  EXPECT_EQ(ExposureValue(brio, 1500, 2.0), 2047);
  EXPECT_EQ(ExposureValue(brio, 4, -2.0), 3);
  // To the step.
  const ControlRange tens{10, 1000, 10, 100};
  EXPECT_EQ(ExposureValue(tens, 100, 1.0 / 3.0), 130);
}

TEST(Exposure, OffsetsAreThirdsFromMinusTwoToTwo) {
  EXPECT_DOUBLE_EQ(RoundExposureOffset(0.0), 0.0);
  EXPECT_DOUBLE_EQ(RoundExposureOffset(0.3), 1.0 / 3.0);
  EXPECT_DOUBLE_EQ(RoundExposureOffset(-0.7), -2.0 / 3.0);
  EXPECT_DOUBLE_EQ(RoundExposureOffset(2.0), 2.0);
  EXPECT_DOUBLE_EQ(RoundExposureOffset(5.0), 2.0);
  EXPECT_DOUBLE_EQ(RoundExposureOffset(-5.0), -2.0);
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
