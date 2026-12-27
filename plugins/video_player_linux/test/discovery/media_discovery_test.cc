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

// Local only: the clip in test/media, files that do not exist, and a socket on
// 127.0.0.1 that takes a connection and never answers, which stands in for a
// camera that is switched off.

#include "media_discovery.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace video_player_linux {
namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

const char* const kClip =
    "file://" VIDEO_PLAYER_TEST_MEDIA_DIR "/h264_720p_bt709.mp4";
const char* const kMissing = "file:///nonexistent/video_player_linux/a.mp4";

struct Answer {
  uint64_t id;
  bool found;
  MediaInfo info;
};

// Collects what a worker reports.
class Answers {
 public:
  DiscoveryWorker::Done Sink() {
    return [this](const uint64_t id, const bool found, MediaInfo info) {
      {
        const std::lock_guard lock(mutex_);
        answers_.push_back({id, found, std::move(info)});
      }
      changed_.notify_all();
    };
  }

  // Waits until |count| answers are in, or |limit| has passed.
  std::vector<Answer> Wait(const size_t count, const milliseconds limit) {
    std::unique_lock lock(mutex_);
    changed_.wait_for(lock, limit, [&] { return answers_.size() >= count; });
    return answers_;
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::vector<Answer> answers_;
};

// Listens on a port of 127.0.0.1 and never reads from a connection.
class SilentServer {
 public:
  SilentServer() : fd_(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
    ok_ = fd_ >= 0 &&
          bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
          listen(fd_, 8) == 0 &&
          getsockname(fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
    // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
    url_ = "rtsp://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/s";
  }
  ~SilentServer() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  SilentServer(const SilentServer&) = delete;
  SilentServer& operator=(const SilentServer&) = delete;

  [[nodiscard]] bool ok() const { return ok_; }
  [[nodiscard]] const std::string& url() const { return url_; }

 private:
  int fd_;
  bool ok_{false};
  std::string url_;
};

bool HaveRtsp() {
  GstElementFactory* factory = gst_element_factory_find("rtspsrc");
  if (!factory) {
    return false;
  }
  gst_object_unref(factory);
  return true;
}

double SecondsSince(const steady_clock::time_point start) {
  return std::chrono::duration<double>(steady_clock::now() - start).count();
}

// PictureSize() for stream caps given as text; "" stands for no caps.
struct Sized {
  int width;
  int height;
  int pad_right;
  int pad_bottom;
  bool operator==(const Sized& o) const {
    return width == o.width && height == o.height && pad_right == o.pad_right &&
           pad_bottom == o.pad_bottom;
  }
};

Sized SizeFor(const char* stream_caps,
              const int decoded_w,
              const int decoded_h) {
  GstCaps* caps =
      *stream_caps != '\0' ? gst_caps_from_string(stream_caps) : nullptr;
  Sized s{};
  PictureSize(caps, decoded_w, decoded_h, s.width, s.height, s.pad_right,
              s.pad_bottom);
  if (caps != nullptr) {
    gst_caps_unref(caps);
  }
  return s;
}

TEST(PictureSize, TakesTheStreamSizeWhenTheDecoderPads) {
  // What an i.MX 8M Plus VPU delivers for 640x360 and for 1080p.
  EXPECT_EQ(SizeFor("video/x-h264, width=640, height=360", 640, 368),
            (Sized{640, 360, 0, 8}));
  EXPECT_EQ(SizeFor("video/x-h264, width=1920, height=1080", 1920, 1088),
            (Sized{1920, 1080, 0, 8}));
  EXPECT_EQ(SizeFor("video/x-h265, width=854, height=480", 896, 512),
            (Sized{854, 480, 42, 32}));
}

TEST(PictureSize, KeepsTheDecodedSizeWhenNothingIsAdded) {
  EXPECT_EQ(SizeFor("video/x-h264, width=1280, height=720", 1280, 720),
            (Sized{1280, 720, 0, 0}));
}

TEST(PictureSize, KeepsTheDecodedSizeWithoutAStreamSize) {
  EXPECT_EQ(SizeFor("", 640, 368), (Sized{640, 368, 0, 0}));
  EXPECT_EQ(SizeFor("video/x-h264", 640, 368), (Sized{640, 368, 0, 0}));
  EXPECT_EQ(SizeFor("video/x-h264, width=640", 640, 368),
            (Sized{640, 368, 0, 0}));
  EXPECT_EQ(SizeFor("video/x-h264, width=0, height=0", 640, 368),
            (Sized{640, 368, 0, 0}));
  EXPECT_EQ(SizeFor("ANY", 640, 368), (Sized{640, 368, 0, 0}));
}

TEST(PictureSize, KeepsTheDecodedSizeWhenPaddingCannotExplainIt) {
  // Smaller than the stream says: a decoder that scales down.
  EXPECT_EQ(SizeFor("video/x-h264, width=1920, height=1080", 960, 540),
            (Sized{960, 540, 0, 0}));
  // A whole coding block or more.
  EXPECT_EQ(SizeFor("video/x-h265, width=640, height=360", 640, 424),
            (Sized{640, 424, 0, 0}));
  EXPECT_EQ(SizeFor("video/x-h265, width=640, height=360", 704, 360),
            (Sized{704, 360, 0, 0}));
  // The most that is padding.
  EXPECT_EQ(SizeFor("video/x-h265, width=640, height=360", 703, 423),
            (Sized{640, 360, 63, 63}));
}

TEST(MediaDiscovery, ReportsNoPaddingForASoftwareDecodedClip) {
  MediaInfo info;
  ASSERT_TRUE(DiscoverMedia(kClip, info));
  EXPECT_EQ(info.pad_right, 0);
  EXPECT_EQ(info.pad_bottom, 0);
}

TEST(MediaDiscovery, ReadsAClipOnTheCallingThread) {
  MediaInfo info;
  ASSERT_TRUE(DiscoverMedia(kClip, info));
  EXPECT_TRUE(info.has_video);
  EXPECT_EQ(info.width, 1280);
  EXPECT_EQ(info.height, 720);
  EXPECT_GT(info.duration, 0);
}

TEST(MediaDiscovery, FindsNothingInAMissingFile) {
  MediaInfo info;
  EXPECT_FALSE(DiscoverMedia(kMissing, info));
}

TEST(MediaDiscovery, WorkerReportsWhatTheCallingThreadReads) {
  MediaInfo direct;
  ASSERT_TRUE(DiscoverMedia(kClip, direct));

  Answers answers;
  DiscoveryWorker worker(answers.Sink());
  worker.Submit(7, kClip);
  const auto got = answers.Wait(1, milliseconds(20000));
  ASSERT_EQ(got.size(), 1U);
  EXPECT_EQ(got[0].id, 7U);
  EXPECT_TRUE(got[0].found);
  EXPECT_EQ(got[0].info.has_video, direct.has_video);
  EXPECT_EQ(got[0].info.has_audio, direct.has_audio);
  EXPECT_EQ(got[0].info.width, direct.width);
  EXPECT_EQ(got[0].info.height, direct.height);
  EXPECT_EQ(got[0].info.duration, direct.duration);
  EXPECT_EQ(got[0].info.n_audio_streams, direct.n_audio_streams);
  EXPECT_EQ(got[0].info.audio_channels, direct.audio_channels);
  EXPECT_EQ(got[0].info.audio_sample_rate, direct.audio_sample_rate);
  EXPECT_EQ(got[0].info.audio_codec, direct.audio_codec);
}

TEST(MediaDiscovery, WorkerAnswersInTheOrderSubmitted) {
  Answers answers;
  DiscoveryWorker worker(answers.Sink());
  worker.Submit(1, kMissing);
  worker.Submit(2, kClip);
  worker.Submit(3, kMissing);
  worker.Submit(4, kClip);
  const auto got = answers.Wait(4, milliseconds(40000));
  ASSERT_EQ(got.size(), 4U);
  for (size_t i = 0; i < got.size(); ++i) {
    EXPECT_EQ(got[i].id, i + 1);
    EXPECT_EQ(got[i].found, i % 2 == 1);
  }
}

TEST(MediaDiscovery, AnIdleWorkerEndsAtOnce) {
  const auto start = steady_clock::now();
  {
    Answers answers;
    const DiscoveryWorker worker(answers.Sink());
  }
  EXPECT_LT(SecondsSince(start), 2.0);
}

TEST(MediaDiscovery, EndingDoesNotWaitForASourceThatNeverAnswers) {
  if (!HaveRtsp()) {
    GTEST_SKIP() << "no rtspsrc element";
  }
  const SilentServer server;
  ASSERT_TRUE(server.ok());

  Answers answers;
  steady_clock::time_point ending;
  {
    DiscoveryWorker worker(answers.Sink());
    worker.Submit(1, server.url());
    worker.Submit(2, kClip);
    // Long enough for the probe to be waiting for the server, and it is
    // still waiting: nothing has been reported.
    EXPECT_TRUE(answers.Wait(1, milliseconds(1500)).empty());
    ending = steady_clock::now();
  }
  EXPECT_LT(SecondsSince(ending), 2.0);
  EXPECT_TRUE(answers.Wait(1, milliseconds(0)).empty());
}

// A probe abandoned once the clip's streams are known hung for good inside
// GStreamer: gst_discoverer_stop() removes their pads while it holds the lock
// that removing one takes.  When that is depends on the machine, so this ends
// workers at many moments of a probe.
TEST(MediaDiscovery, EndingAtAnyMomentOfAProbeDoesNotHang) {
  // How long a whole probe takes here.
  const auto start = steady_clock::now();
  MediaInfo info;
  ASSERT_TRUE(DiscoverMedia(kClip, info));
  const auto whole = steady_clock::now() - start;

  constexpr int kRounds = 200;
  std::mutex mutex;
  std::condition_variable changed;
  bool finished = false;
  std::thread rounds([&] {
    for (int i = 0; i < kRounds; ++i) {
      Answers answers;
      DiscoveryWorker worker(answers.Sink());
      worker.Submit(1, kClip);
      std::this_thread::sleep_for(whole * i / kRounds);
    }
    const std::lock_guard lock(mutex);
    finished = true;
    changed.notify_all();
  });
  {
    std::unique_lock lock(mutex);
    if (!changed.wait_for(lock, std::chrono::seconds(60),
                          [&] { return finished; })) {
      // The thread can neither be joined nor left behind.
      std::cerr << "a worker hangs while it ends\n";
      std::_Exit(1);
    }
  }
  rounds.join();
}

TEST(MediaDiscovery, CancelAllDropsTheProbesAndKeepsTheWorker) {
  if (!HaveRtsp()) {
    GTEST_SKIP() << "no rtspsrc element";
  }
  const SilentServer server;
  ASSERT_TRUE(server.ok());

  Answers answers;
  DiscoveryWorker worker(answers.Sink());
  worker.Submit(1, server.url());
  worker.Submit(2, kClip);
  EXPECT_TRUE(answers.Wait(1, milliseconds(1500)).empty());

  const auto start = steady_clock::now();
  worker.CancelAll();
  worker.Submit(3, kClip);
  const auto got = answers.Wait(1, milliseconds(8000));
  // Well inside the 10 s the silent source would have taken.
  EXPECT_LT(SecondsSince(start), 5.0);
  ASSERT_EQ(got.size(), 1U);
  EXPECT_EQ(got[0].id, 3U);
  EXPECT_TRUE(got[0].found);
}

TEST(MediaDiscovery, CancelAllCanBeCalledWithNothingToCancel) {
  Answers answers;
  DiscoveryWorker worker(answers.Sink());
  worker.CancelAll();
  worker.CancelAll();
  worker.Submit(1, kClip);
  const auto got = answers.Wait(1, milliseconds(20000));
  ASSERT_EQ(got.size(), 1U);
  EXPECT_TRUE(got[0].found);
}

}  // namespace
}  // namespace video_player_linux

// GStreamer does not free the result it was filling in when a probe is
// stopped part-way (under 1 KB each), which the cancelling tests do.
// NOLINTNEXTLINE(bugprone-reserved-identifier,readability-identifier-naming)
extern "C" const char* __lsan_default_suppressions() {
  return "leak:start_discovering\n"
         "leak:gst_discoverer_discover_uri_async\n"
         "leak:gst_bus_async_signal_func\n";
}

int main(int argc, char** argv) {
  gst_init(&argc, &argv);
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
