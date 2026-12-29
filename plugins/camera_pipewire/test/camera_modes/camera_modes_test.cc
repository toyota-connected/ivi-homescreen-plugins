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

#include <array>

#include <gtest/gtest.h>
#include <spa/param/format.h>
#include <spa/param/param.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>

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

TEST(AddCameraOffers, ReadsFormats) {
  std::array<uint8_t, 4096> buffer{};
  spa_pod_builder b{};
  spa_pod_builder_init(&b, buffer.data(), buffer.size());
  std::vector<CameraOffer> offers;
  const auto add = [&offers](void* pod) {
    AddCameraOffers(static_cast<const spa_pod*>(pod), offers);
  };
  const spa_rectangle size{640, 480};
  const spa_rectangle low{32, 32};
  const spa_rectangle high{1920, 1080};
  const spa_fraction f30{30, 1};
  const spa_fraction f60{60, 1};
  const spa_fraction f1{1, 1};

  // As a webcam does: the default rate comes twice.
  add(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_mjpg), SPA_FORMAT_VIDEO_size,
      SPA_POD_Rectangle(&size), SPA_FORMAT_VIDEO_framerate,
      SPA_POD_CHOICE_ENUM_Fraction(3, &f60, &f60, &f30)));
  ASSERT_EQ(offers.size(), 1U);
  EXPECT_EQ(offers[0].format, CameraFormat::kMjpeg);
  EXPECT_EQ(offers[0].min_size.width, 640U);
  EXPECT_EQ(offers[0].rates.size(), 2U);

  add(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
      SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_NV12, SPA_VIDEO_FORMAT_NV12,
                             SPA_VIDEO_FORMAT_YUY2),
      SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&size, &low, &high),
      SPA_FORMAT_VIDEO_framerate,
      SPA_POD_CHOICE_RANGE_Fraction(&f30, &f1, &f60)));
  // An offer for each of the two, the same otherwise.
  ASSERT_EQ(offers.size(), 3U);
  EXPECT_EQ(offers[1].format, CameraFormat::kYuy2);
  EXPECT_EQ(offers[2].format, CameraFormat::kNv12);
  for (size_t i = 1; i < 3; ++i) {
    EXPECT_EQ(offers[i].min_size.width, 32U);
    EXPECT_EQ(offers[i].max_size.height, 1080U);
    ASSERT_TRUE(offers[i].max_rate);
    EXPECT_EQ(offers[i].max_rate->num, 60U);
  }

  // NV12 alone.
  add(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
      SPA_POD_Id(SPA_VIDEO_FORMAT_NV12), SPA_FORMAT_VIDEO_size,
      SPA_POD_Rectangle(&size)));
  ASSERT_EQ(offers.size(), 4U);
  EXPECT_EQ(offers[3].format, CameraFormat::kNv12);
  EXPECT_EQ(offers[3].min_size.width, 640U);

  // Not shown: another format, one for dma-buf, no size, no video, nothing.
  add(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
      SPA_POD_Id(SPA_VIDEO_FORMAT_I420), SPA_FORMAT_VIDEO_size,
      SPA_POD_Rectangle(&size)));
  add(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
      SPA_POD_Id(SPA_VIDEO_FORMAT_YUY2), SPA_FORMAT_VIDEO_modifier,
      SPA_POD_Long(0), SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&size)));
  add(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_mjpg)));
  add(spa_pod_builder_add_object(
      &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
      SPA_POD_Id(SPA_MEDIA_TYPE_audio), SPA_FORMAT_mediaSubtype,
      SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw)));
  add(nullptr);
  EXPECT_EQ(offers.size(), 4U);
}

}  // namespace
