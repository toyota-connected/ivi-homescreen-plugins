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

// Runs with no sound server, or with one that accepts connections and never
// answers: a listening socket in a private XDG_RUNTIME_DIR.  Nothing here can
// reach the real one or make a sound.

#include "audio_sink.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace {

using video_player_linux::audio_sink::Candidates;
using video_player_linux::audio_sink::NeedsSystemClock;
using video_player_linux::audio_sink::Pick;

std::filesystem::path g_dir;  // NOLINT

bool Have(const char* element) {
  GstElementFactory* factory = gst_element_factory_find(element);
  if (factory) {
    gst_object_unref(factory);
  }
  return factory != nullptr;
}

// A socket nobody answers on, gone with the object.
class SilentServer {
 public:
  explicit SilentServer(const std::filesystem::path& path) : path_(path) {
    std::filesystem::create_directories(path.parent_path());
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
    fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    listening_ = bind(fd_, reinterpret_cast<sockaddr*>(&address),
                      sizeof(address)) == 0 &&
                 listen(fd_, 8) == 0;
  }
  ~SilentServer() {
    close(fd_);
    std::filesystem::remove(path_);
  }
  SilentServer(const SilentServer&) = delete;
  SilentServer& operator=(const SilentServer&) = delete;
  [[nodiscard]] bool listening() const { return listening_; }

 private:
  std::filesystem::path path_;
  int fd_{-1};
  bool listening_{};
};

double Seconds(const gint64 since) {
  return static_cast<double>(g_get_monotonic_time() - since) / G_USEC_PER_SEC;
}

TEST(Candidates, OverrideComesFirstAndOnce) {
  const std::vector<std::string> chain = {"pipewiresink", "pulsesink",
                                          "alsasink", "autoaudiosink"};
  EXPECT_EQ(Candidates(nullptr), chain);
  EXPECT_EQ(Candidates(""), chain);
  EXPECT_EQ(Candidates("alsasink"),
            (std::vector<std::string>{"alsasink", "pipewiresink", "pulsesink",
                                      "autoaudiosink"}));
  EXPECT_EQ(Candidates("fakeaudiosink").size(), 5U);
}

TEST(Pick, SkipsWhatDoesNotOpen) {
  EXPECT_EQ(
      Pick({"nosuchsink", "pipewiresink", "pulsesink", "fakesink"}, nullptr),
      "fakesink");
  EXPECT_EQ(Pick({"nosuchsink"}, nullptr), "");
}

TEST(Pick, AutoSinkWithNoDeviceIsNone) {
  if (!Have("autoaudiosink")) {
    GTEST_SKIP();
  }
  EXPECT_EQ(Pick({"autoaudiosink"}, nullptr, 10 * G_USEC_PER_SEC), "");
}

// The configured device is the one tried, not the default, which is missing.
TEST(Pick, TriesTheConfiguredDevice) {
  if (!Have("alsasink")) {
    GTEST_SKIP();
  }
  EXPECT_EQ(Pick({"alsasink"}, nullptr), "");
  EXPECT_EQ(Pick({"alsasink"}, "nothing"), "alsasink");
}

TEST(Pick, PassesOverAServerThatDoesNotAnswer) {
  const SilentServer pipewire(g_dir / "pipewire-0");
  const SilentServer pulse(g_dir / "pulse" / "native");
  ASSERT_TRUE(pipewire.listening() && pulse.listening());
  for (const char* name : {"pipewiresink", "pulsesink"}) {
    if (!Have(name)) {
      continue;
    }
    const gint64 start = g_get_monotonic_time();
    EXPECT_EQ(Pick({name, "fakesink"}, nullptr, G_USEC_PER_SEC / 2),
              "fakesink");
    EXPECT_LT(Seconds(start), 2.0) << name;
    // The second player does not wait for it again.
    const gint64 again = g_get_monotonic_time();
    EXPECT_EQ(Pick({name, "fakesink"}, nullptr, G_USEC_PER_SEC / 2),
              "fakesink");
    EXPECT_LT(Seconds(again), 0.3) << name;
  }
}

TEST(Pick, ManyAtOnceShareAProbe) {
  std::vector<std::thread> threads;
  std::vector<std::string> picked(16);
  threads.reserve(picked.size());
  for (auto& result : picked) {
    threads.emplace_back([&result] { result = Pick({"fakesink"}, nullptr); });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  for (const auto& result : picked) {
    EXPECT_EQ(result, "fakesink");
  }
}

// ALSA's null device keeps no time.
TEST(NeedsSystemClock, AllButTheSoundServers) {
  EXPECT_FALSE(NeedsSystemClock("pipewiresink"));
  EXPECT_FALSE(NeedsSystemClock("pulsesink"));
  EXPECT_TRUE(NeedsSystemClock("alsasink"));
  EXPECT_TRUE(NeedsSystemClock("autoaudiosink"));
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir = (std::filesystem::temp_directory_path() / "vpl-XXXXXX");
  if (!mkdtemp(dir.data())) {
    return 1;
  }
  g_dir = dir;
  std::ofstream(g_dir / "asound.conf") << "pcm.nothing { type null }\n";
  setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
  setenv("ALSA_CONFIG_PATH", (g_dir / "asound.conf").c_str(), 1);
  // The sinks autoaudiosink would try past ALSA's.
  setenv("GST_PLUGIN_FEATURE_RANK",
         "openalsink:NONE,osssink:NONE,oss4sink:NONE,jackaudiosink:NONE", 1);
  unsetenv("PIPEWIRE_REMOTE");
  unsetenv("PIPEWIRE_RUNTIME_DIR");
  unsetenv("PULSE_SERVER");
  unsetenv("PULSE_RUNTIME_PATH");
  gst_init(&argc, &argv);
  testing::InitGoogleTest(&argc, argv);
  const int result = RUN_ALL_TESTS();
  std::filesystem::remove_all(g_dir);
  // Not exit(): a hung probe is still in the server's client library.
  std::_Exit(result);
}
