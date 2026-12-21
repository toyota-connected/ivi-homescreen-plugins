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

// Column NV12 (Broadcom SAND128), a Raspberry Pi HEVC decoder's frames: how
// they are described to EGL, and when the import may take them.

#include "dmabuf_import.h"

#include <gst/video/video.h>
#include <gtest/gtest.h>

namespace {

using video_player_linux::dmabuf_import::ColumnLayout;
using video_player_linux::dmabuf_import::ColumnNv12Layout;
using video_player_linux::dmabuf_import::Importer;
using video_player_linux::dmabuf_import::IsColumnNv12;
using video_player_linux::dmabuf_probe::EglCaps;

constexpr uint64_t kSand128 = 0x0700000000000004;
constexpr uint64_t kLinear = 0;
constexpr uint32_t kNv12 = 0x3231564e;

EglCaps ExternalNv12(std::vector<uint64_t> modifiers) {
  EglCaps caps;
  caps.egl_import = true;
  caps.egl_modifiers = true;
  caps.gl_image = true;
  caps.gl_external = true;
  caps.formats = {kNv12};
  caps.nv12_modifiers = std::move(modifiers);
  return caps;
}

// What a Pi 4 hands out for 1080p: 135 tiles of 8 rows, a buffer a plane.
TEST(ColumnLayout, ABufferAPlane) {
  const ColumnLayout l = ColumnNv12Layout(1920, 1080, 135, /*split=*/true);
  EXPECT_EQ(l.modifier, kSand128);
  EXPECT_EQ(l.columns_width, 1920);
  EXPECT_EQ(l.rows[0], 1080);
  EXPECT_EQ(l.rows[1], 540);
  // Each plane's pitch is its own rows a column.
  EXPECT_EQ(l.pitch[0], 1080);
  EXPECT_EQ(l.pitch[1], 540);
  EXPECT_EQ(l.offset[0], 0);
  EXPECT_EQ(l.offset[1], 0);
}

TEST(ColumnLayout, OneBufferCarriesTheRowsInTheModifier) {
  const ColumnLayout l = ColumnNv12Layout(1920, 1080, 135, /*split=*/false);
  EXPECT_EQ(l.modifier, kSand128 | (uint64_t{1620} << 8));
  EXPECT_EQ(l.rows[0], 1620);
  EXPECT_EQ(l.rows[1], 0);
  EXPECT_EQ(l.pitch[0], 1920);
  EXPECT_EQ(l.pitch[1], 1920);
  // The chroma plane begins after the first column's luma rows.
  EXPECT_EQ(l.offset[0], 0);
  EXPECT_EQ(l.offset[1], 1080 * 128);
}

TEST(ColumnLayout, WithoutTilesTheHeightRoundsUpToEightRows) {
  EXPECT_EQ(ColumnNv12Layout(1920, 1080, 0, true).rows[0], 1080);
  EXPECT_EQ(ColumnNv12Layout(1280, 714, 0, true).rows[0], 720);
  EXPECT_EQ(ColumnNv12Layout(1280, 714, 0, true).rows[1], 360);
}

TEST(ColumnLayout, WidthRoundsUpToWholeColumns) {
  EXPECT_EQ(ColumnNv12Layout(1280, 720, 90, true).columns_width, 1280);
  EXPECT_EQ(ColumnNv12Layout(1300, 720, 90, true).columns_width, 1408);
  EXPECT_EQ(ColumnNv12Layout(64, 64, 8, true).columns_width, 128);
}

TEST(ColumnUsable, NeedsTheSandModifierListedForNv12) {
  EXPECT_TRUE(Importer::ColumnUsable(ExternalNv12({kLinear, kSand128})));
  // A driver that lists it with a height counts too.
  EXPECT_TRUE(
      Importer::ColumnUsable(ExternalNv12({kSand128 | (uint64_t{1620} << 8)})));
  EXPECT_FALSE(Importer::ColumnUsable(ExternalNv12({kLinear})));
  EXPECT_FALSE(Importer::ColumnUsable(ExternalNv12({})));
  // Another Broadcom layout (UIF) is not it.
  EXPECT_FALSE(Importer::ColumnUsable(ExternalNv12({0x0700000000000006})));
}

TEST(ColumnUsable, NeedsExternalTexturesAndModifiers) {
  EglCaps caps = ExternalNv12({kSand128});
  caps.gl_external = false;
  EXPECT_FALSE(Importer::ColumnUsable(caps));
  caps = ExternalNv12({kSand128});
  caps.egl_modifiers = false;
  EXPECT_FALSE(Importer::ColumnUsable(caps));
  caps = ExternalNv12({kSand128});
  caps.egl_import = false;
  EXPECT_FALSE(Importer::ColumnUsable(caps));
}

TEST(IsColumnNv12, OnlyTheColumnFormat) {
  EXPECT_FALSE(IsColumnNv12(GST_VIDEO_FORMAT_NV12));
  EXPECT_FALSE(IsColumnNv12(GST_VIDEO_FORMAT_I420));
  EXPECT_FALSE(IsColumnNv12(GST_VIDEO_FORMAT_UNKNOWN));
  // Only GStreamer builds for the boards have the format; where this one
  // does, its name is recognized.
  const GstVideoFormat column = gst_video_format_from_string("NV12_128C8");
  if (column != GST_VIDEO_FORMAT_UNKNOWN) {
    EXPECT_TRUE(IsColumnNv12(column));
  }
}

}  // namespace
