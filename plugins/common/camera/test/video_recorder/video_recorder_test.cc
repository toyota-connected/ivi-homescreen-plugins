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

// Records made-up pictures and sound, and reads the files back.

#include "video_recorder.h"

#include <sys/resource.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <gst/gst.h>
#include <gst/pbutils/pbutils.h>
#include <gtest/gtest.h>

#include "mp4_turn.h"

namespace {

using camera_plugin::TrimMp4;
using camera_plugin::TurnMp4;
using camera_plugin::VideoRecorder;

constexpr int64_t kMs = 1'000'000;
constexpr int64_t kStart = 7'000'000 * kMs;
constexpr int kWidth = 320;
constexpr int kHeight = 240;

struct Found {
  std::string video;
  std::string sound;
  unsigned width{};
  unsigned height{};
  double seconds{};
  std::string turn;
};

class VideoRecorderTest : public testing::Test {
 protected:
  void SetUp() override {
    gst_init(nullptr, nullptr);
    std::string name =
        (std::filesystem::temp_directory_path() / "recorder_XXXXXX").string();
    ASSERT_NE(mkdtemp(name.data()), nullptr);
    directory_ = name;
    settings_.path = (directory_ / "video.mp4").string();
    settings_.width = kWidth;
    settings_.height = kHeight;
  }
  void TearDown() override { std::filesystem::remove_all(directory_); }

  static void AddPicture(VideoRecorder& recorder, const int64_t at) {
    static std::vector<uint8_t> y(kWidth * kHeight);
    static const std::vector<uint8_t> uv(kWidth * kHeight / 4, 128);
    const auto shade = static_cast<uint8_t>(16 + at / kMs / 10 % 200);
    std::fill(y.begin(), y.end(), shade);
    recorder.AddPicture(
        {y.data(), uv.data(), uv.data(), kWidth, kWidth / 2, kWidth / 2},
        kStart + at);
    // As from a camera: the encoder is given time.
    usleep(5000);
  }
  // 20 ms of a tone.
  static void AddSound(VideoRecorder& recorder, const int64_t at) {
    std::vector<int16_t> samples(static_cast<size_t>(960) * 2);
    for (size_t i = 0; i < samples.size(); ++i) {
      samples[i] = static_cast<int16_t>(
          8000 * std::sin(std::floor(static_cast<double>(i) / 2) * 0.0576));
    }
    recorder.AddSound(samples.data(), 960, kStart + at);
  }
  // Pictures at 25 a second, and sound, from |from| until |to| ms.
  static void Add(VideoRecorder& recorder,
                  const int from,
                  const int to,
                  const bool sound) {
    for (int ms = from; ms < to; ms += 20) {
      if (ms % 40 == 0) {
        AddPicture(recorder, ms * kMs);
      }
      if (sound) {
        AddSound(recorder, ms * kMs);
      }
    }
  }

  // False where GStreamer has no encoders to test with.
  static bool Begin(VideoRecorder& recorder) {
    const auto why = recorder.Begin();
    if (!why) {
      return true;
    }
    EXPECT_NE(why->find("encoder"), std::string::npos) << *why;
    return false;
  }

  [[nodiscard]] Found Read() const {
    Found found;
    GError* error = nullptr;
    GstDiscoverer* discoverer = gst_discoverer_new(10 * GST_SECOND, &error);
    EXPECT_NE(discoverer, nullptr);
    gchar* uri = gst_filename_to_uri(settings_.path.c_str(), nullptr);
    GstDiscovererInfo* info =
        gst_discoverer_discover_uri(discoverer, uri, &error);
    g_free(uri);
    EXPECT_EQ(error, nullptr) << (error ? error->message : "");
    g_clear_error(&error);
    if (info == nullptr) {
      g_object_unref(discoverer);
      return found;
    }
    found.seconds =
        static_cast<double>(gst_discoverer_info_get_duration(info)) / 1e9;
    GList* streams = gst_discoverer_info_get_stream_list(info);
    for (const GList* it = streams; it != nullptr; it = it->next) {
      auto* stream = static_cast<GstDiscovererStreamInfo*>(it->data);
      GstCaps* caps = gst_discoverer_stream_info_get_caps(stream);
      if (caps == nullptr) {
        continue;
      }
      const std::string name =
          gst_structure_get_name(gst_caps_get_structure(caps, 0));
      gst_caps_unref(caps);
      if (GST_IS_DISCOVERER_VIDEO_INFO(stream)) {
        auto* video = GST_DISCOVERER_VIDEO_INFO(stream);
        found.video = name;
        found.width = gst_discoverer_video_info_get_width(video);
        found.height = gst_discoverer_video_info_get_height(video);
        const GstTagList* tags = gst_discoverer_stream_info_get_tags(stream);
        gchar* turn = nullptr;
        if (tags != nullptr &&
            gst_tag_list_get_string(tags, GST_TAG_IMAGE_ORIENTATION, &turn)) {
          found.turn = turn;
          g_free(turn);
        }
      } else if (GST_IS_DISCOVERER_AUDIO_INFO(stream)) {
        found.sound = name;
      }
    }
    gst_discoverer_stream_info_list_free(streams);
    gst_discoverer_info_unref(info);
    g_object_unref(discoverer);
    return found;
  }

  std::filesystem::path directory_;
  VideoRecorder::Settings settings_;
};

TEST_F(VideoRecorderTest, RecordsPictures) {
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  Add(recorder, 0, 2000, false);
  ASSERT_EQ(recorder.Finish(), std::nullopt);
  const Found found = Read();
  EXPECT_EQ(found.video, "video/x-h264");
  EXPECT_EQ(found.sound, "");
  EXPECT_EQ(found.width, 320U);
  EXPECT_EQ(found.height, 240U);
  EXPECT_NEAR(found.seconds, 2.0, 0.1);
}

TEST_F(VideoRecorderTest, RecordsSoundWithThePictures) {
  settings_.sound = true;
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  Add(recorder, 0, 2000, true);
  ASSERT_EQ(recorder.Finish(), std::nullopt);
  const Found found = Read();
  EXPECT_EQ(found.video, "video/x-h264");
  EXPECT_EQ(found.sound, "audio/mpeg");
  EXPECT_NEAR(found.seconds, 2.0, 0.15);
}

TEST_F(VideoRecorderTest, GoesOnWhenTheSoundStops) {
  settings_.sound = true;
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  Add(recorder, 0, 400, true);
  Add(recorder, 400, 4000, false);
  ASSERT_EQ(recorder.Finish(), std::nullopt);
  EXPECT_NEAR(Read().seconds, 4.0, 0.2);
}

TEST_F(VideoRecorderTest, LeavesPausesOut) {
  settings_.sound = true;
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  Add(recorder, 0, 1000, true);
  recorder.Pause(kStart + 1000 * kMs);
  Add(recorder, 1000, 3000, true);
  recorder.Resume(kStart + 3000 * kMs);
  Add(recorder, 3000, 4000, true);
  ASSERT_EQ(recorder.Finish(), std::nullopt);
  EXPECT_NEAR(Read().seconds, 2.0, 0.15);
}

TEST_F(VideoRecorderTest, SaysHowFarToTurnIt) {
  for (const auto& [rotation, turn] : std::vector<std::pair<int, std::string>>{
           {90, "rotate-270"}, {180, "rotate-180"}, {270, "rotate-90"}}) {
    settings_.rotation = rotation;
    VideoRecorder recorder(settings_);
    if (!Begin(recorder)) {
      GTEST_SKIP() << "no encoder";
    }
    Add(recorder, 0, 200, false);
    ASSERT_EQ(recorder.Finish(), std::nullopt);
    EXPECT_EQ(Read().turn, turn);
  }
}

// A sound track has no size, and a file cut short no header.
TEST_F(VideoRecorderTest, TurnsOnlyAWholeVideo) {
  EXPECT_FALSE(TurnMp4(settings_.path + ".missing", 90));
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  Add(recorder, 0, 200, false);
  ASSERT_EQ(recorder.Finish(), std::nullopt);
  EXPECT_TRUE(TurnMp4(settings_.path, 90));
  EXPECT_EQ(Read().turn, "rotate-90");
  std::filesystem::resize_file(settings_.path, 200);
  EXPECT_FALSE(TurnMp4(settings_.path, 90));
}

// Stands in for a full disk: no file of this process grows past |bytes|.
class FileLimit {
 public:
  explicit FileLimit(const rlim_t bytes) {
    handler_ = std::signal(SIGXFSZ, SIG_IGN);
    getrlimit(RLIMIT_FSIZE, &before_);
    const rlimit limit{bytes, before_.rlim_max};
    setrlimit(RLIMIT_FSIZE, &limit);
  }
  ~FileLimit() {
    setrlimit(RLIMIT_FSIZE, &before_);
    std::signal(SIGXFSZ, handler_);
  }
  FileLimit(const FileLimit&) = delete;
  FileLimit& operator=(const FileLimit&) = delete;

 private:
  rlimit before_{};
  void (*handler_)(int){};
};

TEST_F(VideoRecorderTest, KeepsWhatCameBeforeTheDiskWasFull) {
  settings_.sound = true;
  settings_.sound_bitrate = 128000;
  // Some need many more bytes for these pictures.
  settings_.encoders = {"x264enc", "openh264enc", "vah264enc", "v4l2h264enc"};
  settings_.rotation = 90;
  std::atomic<int> stops{0};
  settings_.on_stopped = [&](const std::string& why) {
    EXPECT_FALSE(why.empty());
    ++stops;
  };
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  {
    // The sound alone is 16 KB a second, so this is full in half the time.
    const FileLimit limit(100'000);
    Add(recorder, 0, 12000, true);
    EXPECT_EQ(stops, 1);  // before it is asked to finish
    EXPECT_EQ(recorder.Finish(), std::nullopt);
  }
  EXPECT_EQ(stops, 1);
  const Found found = Read();
  EXPECT_EQ(found.video, "video/x-h264");
  EXPECT_EQ(found.sound, "audio/mpeg");
  EXPECT_GT(found.seconds, 1.0);
  EXPECT_LT(found.seconds, 12.0);
  EXPECT_EQ(found.turn, "rotate-270");
}

TEST_F(VideoRecorderTest, GivesAReasonWhereNothingFits) {
  settings_.sound = true;
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  const FileLimit limit(500);
  Add(recorder, 0, 3000, true);
  EXPECT_TRUE(recorder.Finish());
}

// As the app's end leaves it.
TEST_F(VideoRecorderTest, PlaysAFileCutShort) {
  settings_.sound = true;
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  Add(recorder, 0, 6000, true);
  ASSERT_EQ(recorder.Finish(), std::nullopt);
  const auto size = std::filesystem::file_size(settings_.path);
  std::filesystem::resize_file(settings_.path, size * 3 / 4);
  EXPECT_GT(Read().seconds, 2.0);
  ASSERT_TRUE(TrimMp4(settings_.path));
  // Whole pieces of a second, and not the 6 seconds it was to have.
  EXPECT_NEAR(Read().seconds, 4.0, 1.1);
  const auto trimmed = std::filesystem::file_size(settings_.path);
  EXPECT_LT(trimmed, size * 3 / 4);
  EXPECT_GT(Read().seconds, 2.0);
  // It is whole now.
  ASSERT_TRUE(TrimMp4(settings_.path));
  EXPECT_EQ(std::filesystem::file_size(settings_.path), trimmed);
  std::filesystem::resize_file(settings_.path, 200);
  EXPECT_FALSE(TrimMp4(settings_.path));
  EXPECT_EQ(std::filesystem::file_size(settings_.path), 200U);
  EXPECT_FALSE(TrimMp4(settings_.path + ".missing"));
}

// Each that is there and works: they are set up differently.
TEST_F(VideoRecorderTest, RecordsWithEveryEncoder) {
  int tried = 0;
  for (const char* encoder :
       {"v4l2h264enc", "vah264enc", "vah264lpenc", "x264enc", "openh264enc"}) {
    settings_.encoders = {encoder};
    VideoRecorder recorder(settings_);
    if (recorder.Begin()) {
      continue;
    }
    ++tried;
    Add(recorder, 0, 1000, false);
    EXPECT_EQ(recorder.Finish(), std::nullopt) << encoder;
    const Found found = Read();
    EXPECT_EQ(found.video, "video/x-h264") << encoder;
    EXPECT_NEAR(found.seconds, 1.0, 0.1) << encoder;
    std::cout << "recorded with " << encoder << "\n";
  }
  if (tried == 0) {
    GTEST_SKIP() << "no encoder";
  }
}

TEST_F(VideoRecorderTest, GivesAReasonWithoutPictures) {
  VideoRecorder recorder(settings_);
  if (!Begin(recorder)) {
    GTEST_SKIP() << "no encoder";
  }
  EXPECT_EQ(recorder.Finish(), "no picture came");
  EXPECT_EQ(recorder.Finish(), "not recording");
}

TEST_F(VideoRecorderTest, GivesAReasonWithoutAnEncoder) {
  settings_.encoders = {"nosuchencoder"};
  VideoRecorder recorder(settings_);
  EXPECT_TRUE(recorder.Begin());
}

TEST_F(VideoRecorderTest, GivesAReasonWhereItCannotWrite) {
  settings_.path = "/nonexistent/video.mp4";
  VideoRecorder recorder(settings_);
  const auto why = recorder.Begin();
  // Some see it only as the first data comes.
  if (!why) {
    Add(recorder, 0, 200, false);
    EXPECT_TRUE(recorder.Finish());
  }
}

}  // namespace
