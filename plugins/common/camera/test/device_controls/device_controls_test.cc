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

#include "camera/device_controls.h"

#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace camera_plugin {
namespace {

constexpr ControlRange kBrio{100, 400, 1, 100};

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

// A camera that keeps what it is set to.
struct Values {
  std::vector<Control> controls;
  std::map<uint32_t, int32_t> now;
  bool refuses{};
};

class FakeDevice final : public ControlDevice {
 public:
  explicit FakeDevice(Values* values) : values_(values) {}
  std::vector<Control> List() override { return values_->controls; }
  std::optional<int32_t> Value(const Control& control) override {
    const auto it = values_->now.find(control.id);
    return it != values_->now.end() ? std::optional(it->second) : std::nullopt;
  }
  bool Set(const Control& control, const int32_t value) override {
    if (!values_->refuses) {
      values_->now[control.id] = value;
    }
    return !values_->refuses;
  }

 private:
  Values* values_;
};

// As the MX Brio has them.
Values Brio() {
  Values values;
  values.controls = {
      {kZoomAbsolute, Control::Kind::kRange, kBrio, {}},
      {kAutoExposure, Control::Kind::kMenu, {1, 3, 1, 3}, {1, 3}},
      {kExposureAbsolute, Control::Kind::kRange, {3, 2047, 1, 156}, {}},
      {kAutoFocus, Control::Kind::kBool, {0, 1, 1, 1}, {}}};
  values.now = {{kZoomAbsolute, 100},
                {kAutoExposure, 3},
                {kExposureAbsolute, 200},
                {kAutoFocus, 1}};
  return values;
}

TEST(DeviceControls, LocksAndOffsetsTheExposure) {
  Values brio = Brio();
  DeviceControls controls(std::make_unique<FakeDevice>(&brio));
  EXPECT_TRUE(controls.TakesOffsets());
  // Only with the exposure locked.
  EXPECT_NE(controls.SetOffset(1.0), nullptr);
  EXPECT_EQ(controls.SetOffset(0.0), nullptr);

  EXPECT_EQ(controls.LockExposure(true), nullptr);
  EXPECT_EQ(brio.now[kAutoExposure], kExposureManual);
  EXPECT_EQ(controls.SetOffset(1.0), nullptr);
  EXPECT_EQ(brio.now[kExposureAbsolute], 400);
  // Locked again, it is still offset from the time it had first.
  EXPECT_EQ(controls.LockExposure(true), nullptr);
  EXPECT_EQ(brio.now[kExposureAbsolute], 400);
  EXPECT_EQ(controls.SetOffset(-1.0), nullptr);
  EXPECT_EQ(brio.now[kExposureAbsolute], 100);

  EXPECT_EQ(controls.LockExposure(false), nullptr);
  EXPECT_EQ(brio.now[kAutoExposure], kExposureAperturePriority);
  EXPECT_EQ(brio.now[kExposureAbsolute], 200);
}

TEST(DeviceControls, ZoomsAndFocuses) {
  Values brio = Brio();
  DeviceControls controls(std::make_unique<FakeDevice>(&brio));
  EXPECT_DOUBLE_EQ(controls.MaxZoom(), 4.0);
  EXPECT_EQ(controls.SetZoom(2.0), nullptr);
  EXPECT_EQ(brio.now[kZoomAbsolute], 200);
  EXPECT_EQ(controls.LockFocus(true), nullptr);
  EXPECT_EQ(brio.now[kAutoFocus], 0);
  EXPECT_EQ(controls.LockExposure(true), nullptr);
  controls.Reset();
  EXPECT_EQ(brio.now[kAutoFocus], 1);
  EXPECT_EQ(brio.now[kAutoExposure], kExposureAperturePriority);

  brio.refuses = true;
  EXPECT_NE(controls.SetZoom(1.0), nullptr);
  EXPECT_NE(controls.LockExposure(true), nullptr);
  EXPECT_NE(controls.LockFocus(true), nullptr);
}

TEST(DeviceControls, TakesWhatACameraWithoutControlsCan) {
  Values none;
  DeviceControls controls(std::make_unique<FakeDevice>(&none));
  controls.Reset();
  EXPECT_DOUBLE_EQ(controls.MaxZoom(), 1.0);
  EXPECT_EQ(controls.SetZoom(1.0), nullptr);
  EXPECT_FALSE(controls.TakesOffsets());
  EXPECT_NE(controls.LockExposure(true), nullptr);
  EXPECT_EQ(controls.LockExposure(false), nullptr);
  EXPECT_EQ(controls.LockFocus(true), nullptr);
}

}  // namespace
}  // namespace camera_plugin
