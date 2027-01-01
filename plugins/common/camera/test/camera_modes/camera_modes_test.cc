/*
 * Copyright 2020-2025 Toyota Connected North America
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

#include "camera_modes.h"

#include <optional>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace {

constexpr CameraRate k5{5, 1};
constexpr CameraRate k15{15, 1};
constexpr CameraRate k30{30, 1};
constexpr CameraRate k60{60, 1};

CameraOffer Offer(const CameraFormat format,
                  const CameraSize size,
                  std::vector<CameraRate> rates) {
  return {format, size, size, std::move(rates), {}, {}};
}

CameraWish Wish(const std::optional<CameraSize> size, const double fps = 30) {
  CameraWish wish;
  wish.size = size;
  wish.fps = fps;
  return wish;
}

// A USB 2 webcam: YUY2 is slow when it is large.
std::vector<CameraOffer> Webcam() {
  return {Offer(CameraFormat::kMjpeg, {1920, 1080}, {k60, k30}),
          Offer(CameraFormat::kMjpeg, {1280, 720}, {k60, k30}),
          Offer(CameraFormat::kMjpeg, {640, 480}, {k60, k30}),
          Offer(CameraFormat::kYuy2, {1920, 1080}, {k5}),
          Offer(CameraFormat::kYuy2, {640, 480}, {k15, k30}),
          Offer(CameraFormat::kYuy2, {160, 120}, {k30})};
}

void Expect(const std::optional<CameraMode>& mode,
            const CameraFormat format,
            const CameraSize size,
            const std::optional<CameraRate> rate) {
  ASSERT_TRUE(mode);
  EXPECT_EQ(mode->format, format);
  EXPECT_EQ(mode->size.width, size.width);
  EXPECT_EQ(mode->size.height, size.height);
  EXPECT_TRUE(mode->rate == rate) << (mode->rate ? mode->rate->value() : 0);
}

TEST(ChooseCameraMode, SizeThenRateThenYuy2) {
  const auto offers = Webcam();
  Expect(ChooseCameraMode(offers, Wish(CameraSize{640, 480})),
         CameraFormat::kYuy2, {640, 480}, k30);
  Expect(ChooseCameraMode(offers, Wish(CameraSize{640, 480}, 60)),
         CameraFormat::kMjpeg, {640, 480}, k60);
  Expect(ChooseCameraMode(offers, Wish(CameraSize{1920, 1080})),
         CameraFormat::kMjpeg, {1920, 1080}, k30);
  // The slow one is enough.
  Expect(ChooseCameraMode(offers, Wish(CameraSize{1920, 1080}, 5)),
         CameraFormat::kYuy2, {1920, 1080}, k5);
}

TEST(ChooseCameraMode, Yuy2ThenNv12ThenMjpeg) {
  const std::vector<CameraOffer> all{
      Offer(CameraFormat::kMjpeg, {640, 480}, {k30}),
      Offer(CameraFormat::kNv12, {640, 480}, {k30}),
      Offer(CameraFormat::kYuy2, {640, 480}, {k30})};
  Expect(ChooseCameraMode(all, Wish(CameraSize{640, 480})), CameraFormat::kYuy2,
         {640, 480}, k30);
  const std::vector<CameraOffer> no_yuy2(all.begin(), all.begin() + 2);
  Expect(ChooseCameraMode(no_yuy2, Wish(CameraSize{640, 480})),
         CameraFormat::kNv12, {640, 480}, k30);
  // A rate before a format: NV12 at 60 over YUY2 at 30.
  const std::vector<CameraOffer> faster{
      Offer(CameraFormat::kYuy2, {640, 480}, {k30}),
      Offer(CameraFormat::kNv12, {640, 480}, {k60, k30})};
  Expect(ChooseCameraMode(faster, Wish(CameraSize{640, 480}, 60)),
         CameraFormat::kNv12, {640, 480}, k60);
  CameraWish nv12 = Wish(CameraSize{640, 480});
  nv12.format = CameraFormat::kNv12;
  Expect(ChooseCameraMode(all, nv12), CameraFormat::kNv12, {640, 480}, k30);
}

TEST(ChooseCameraMode, NearestSize) {
  const auto offers = Webcam();
  // The largest that fits.
  Expect(ChooseCameraMode(offers, Wish(CameraSize{3840, 2160})),
         CameraFormat::kMjpeg, {1920, 1080}, k30);
  Expect(ChooseCameraMode(offers, Wish(CameraSize{320, 240})),
         CameraFormat::kYuy2, {160, 120}, k30);
  // None fits.
  Expect(ChooseCameraMode(offers, Wish(CameraSize{100, 100})),
         CameraFormat::kYuy2, {160, 120}, k30);
  Expect(ChooseCameraMode(offers, Wish({})), CameraFormat::kMjpeg, {1920, 1080},
         k30);
}

TEST(ChooseCameraMode, KeepsToTheLimitAndTheFormat) {
  const auto offers = Webcam();
  auto wish = Wish({});
  wish.limit = 1300;
  Expect(ChooseCameraMode(offers, wish), CameraFormat::kMjpeg, {1280, 720},
         k30);
  wish = Wish(CameraSize{1920, 1080});
  wish.format = CameraFormat::kYuy2;
  Expect(ChooseCameraMode(offers, wish), CameraFormat::kYuy2, {1920, 1080}, k5);
  wish = Wish({});
  wish.limit = 100;
  EXPECT_FALSE(ChooseCameraMode(offers, wish));
  EXPECT_FALSE(ChooseCameraMode({}, Wish({})));
}

TEST(ChooseCameraMode, TakesNtscFor30) {
  const std::vector<CameraOffer> offers = {
      Offer(CameraFormat::kYuy2, {640, 480}, {k60, {30000, 1001}})};
  Expect(ChooseCameraMode(offers, Wish(CameraSize{640, 480})),
         CameraFormat::kYuy2, {640, 480}, CameraRate{30000, 1001});
}

TEST(ChooseCameraMode, Ranges) {
  const std::vector<CameraOffer> offers = {
      {CameraFormat::kYuy2, {32, 32}, {1601, 1200}, {}, k5, k60}};
  Expect(ChooseCameraMode(offers, Wish(CameraSize{1280, 720})),
         CameraFormat::kYuy2, {1280, 720}, k30);
  Expect(ChooseCameraMode(offers, Wish({}, 90)), CameraFormat::kYuy2,
         {1600, 1200}, k60);
  Expect(ChooseCameraMode(offers, Wish(CameraSize{1280, 720}, 1)),
         CameraFormat::kYuy2, {1280, 720}, k5);
  // A camera that does not say its rate.
  Expect(ChooseCameraMode({Offer(CameraFormat::kYuy2, {640, 480}, {})},
                          Wish(CameraSize{640, 480})),
         CameraFormat::kYuy2, {640, 480}, std::nullopt);
}

}  // namespace
