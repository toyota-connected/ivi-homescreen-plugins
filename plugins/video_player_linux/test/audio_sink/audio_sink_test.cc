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

// Runs with no sound server, with one that accepts connections and never
// answers, or with a PipeWire that has no hardware: all in a private
// XDG_RUNTIME_DIR.  Nothing here can
// reach the real one or make a sound.

#include "audio_sink.h"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace {

using video_player_linux::audio_sink::Candidates;
using video_player_linux::audio_sink::ForgetOutputs;
using video_player_linux::audio_sink::Make;
using video_player_linux::audio_sink::NeedsSystemClock;
using video_player_linux::audio_sink::NoteLocalUnusable;
using video_player_linux::audio_sink::Pick;

std::filesystem::path g_dir;  // NOLINT

bool Have(const char* element) {
  GstElementFactory* factory = gst_element_factory_find(element);
  if (factory) {
    gst_object_unref(factory);
  }
  return factory != nullptr;
}

constexpr char kNullSink[] = R"({ factory = adapter args = {
    factory.name = support.null-audio-sink node.name = nowhere
    media.class = Audio/Sink audio.position = "FL,FR" } })";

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

// A PipeWire daemon with no session manager, so it opens no hardware, and with
// |objects| as its only nodes.
class PipeWire {
 public:
  explicit PipeWire(const std::string& objects) {
    const std::filesystem::path conf = g_dir / "pipewire.conf";
    std::ofstream(conf) << R"(
context.properties = { core.daemon = true core.name = pipewire-0 }
context.spa-libs = {
  audio.convert.* = audioconvert/libspa-audioconvert
  support.* = support/libspa-support
}
context.modules = [
  { name = libpipewire-module-protocol-native }
  { name = libpipewire-module-client-node }
  { name = libpipewire-module-adapter }
  { name = libpipewire-module-metadata }
  { name = libpipewire-module-access }
  { name = libpipewire-module-client-device }
  { name = libpipewire-module-link-factory }
  { name = libpipewire-module-session-manager }
]
context.objects = [ )" << objects
                        << " ]\n";
    const std::string path = conf.string();
    const char* argv[] = {"pipewire", "-c", path.c_str(), nullptr};
    running_ =
        g_spawn_async(nullptr, const_cast<gchar**>(argv), nullptr,
                      static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH |
                                               G_SPAWN_DO_NOT_REAP_CHILD),
                      nullptr, nullptr, &pid_, nullptr) != FALSE;
    for (int i = 0;
         running_ && i < 100 && !std::filesystem::exists(g_dir / "pipewire-0");
         ++i) {
      g_usleep(20000);
    }
  }
  ~PipeWire() {
    if (running_) {
      kill(pid_, SIGTERM);
      waitpid(pid_, nullptr, 0);
      g_spawn_close_pid(pid_);
    }
    std::filesystem::remove(g_dir / "pipewire-0");
  }
  PipeWire(const PipeWire&) = delete;
  PipeWire& operator=(const PipeWire&) = delete;
  [[nodiscard]] bool started() const { return running_; }
  [[nodiscard]] static bool listening() {
    return std::filesystem::exists(g_dir / "pipewire-0");
  }

 private:
  GPid pid_{};
  bool running_{};
};

// WirePlumber with every kind of hardware off, its state in g_dir.
class SessionManager {
 public:
  SessionManager() {
    const std::filesystem::path dir =
        g_dir / "wireplumber" / "wireplumber.conf.d";
    std::filesystem::create_directories(dir);
    std::ofstream(dir / "test.conf") << R"(
wireplumber.profiles = { test = {
  inherits = [ base ]
  support.dbus = disabled
  hardware.audio = disabled
  hardware.bluetooth = disabled
  hardware.video-capture = disabled
  metadata.sm-settings = required
  metadata.sm-objects = required
  policy.standard = required
} }
)";
    const char* argv[] = {"wireplumber", "-p", "test", nullptr};
    gchar** env = g_get_environ();
    env = g_environ_setenv(env, "XDG_CONFIG_HOME", g_dir.c_str(), TRUE);
    env = g_environ_setenv(env, "XDG_STATE_HOME", g_dir.c_str(), TRUE);
    env = g_environ_unsetenv(env, "DBUS_SESSION_BUS_ADDRESS");
    started_ = g_spawn_async(
                   nullptr, const_cast<gchar**>(argv), env,
                   static_cast<GSpawnFlags>(
                       G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD |
                       G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL),
                   nullptr, nullptr, &pid_, nullptr) != FALSE;
    g_strfreev(env);
    g_usleep(G_USEC_PER_SEC);
    // Ended already: an older one, without these settings.
    started_ = started_ && waitpid(pid_, nullptr, WNOHANG) == 0;
  }
  ~SessionManager() {
    if (started_) {
      kill(pid_, SIGTERM);
      waitpid(pid_, nullptr, 0);
    }
  }
  SessionManager(const SessionManager&) = delete;
  SessionManager& operator=(const SessionManager&) = delete;
  [[nodiscard]] bool started() const { return started_; }

 private:
  GPid pid_{};
  bool started_{};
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

TEST(Pick, PassesOverUnusableLocalSinks) {
  NoteLocalUnusable(true);
  EXPECT_EQ(Pick({"fakesink"}, nullptr), "");
  NoteLocalUnusable(false);
  EXPECT_EQ(Pick({"fakesink"}, nullptr), "fakesink");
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

// The sink opens on a server with nothing to play to, and then never plays.
TEST(Pick, PassesOverAServerWithNoOutput) {
  if (!Have("pipewiresink")) {
    GTEST_SKIP();
  }
  ForgetOutputs();
  {
    const PipeWire server("");
    if (!server.started()) {
      GTEST_SKIP() << "no pipewire daemon";
    }
    ASSERT_TRUE(PipeWire::listening());
    EXPECT_EQ(Pick({"pipewiresink", "fakesink"}, nullptr), "fakesink");
  }
  const PipeWire server(kNullSink);
  ASSERT_TRUE(server.started() && PipeWire::listening());
  EXPECT_EQ(Pick({"pipewiresink", "fakesink"}, nullptr), "pipewiresink");
}

// Listing a server's outputs while a sink is being set up can hang both, so a
// second player soon after the first does not.
TEST(Pick, AsksForAnOutputOnceInAWhile) {
  if (!Have("pipewiresink")) {
    GTEST_SKIP();
  }
  ForgetOutputs();
  {
    const PipeWire server(kNullSink);
    if (!server.started()) {
      GTEST_SKIP() << "no pipewire daemon";
    }
    ASSERT_TRUE(PipeWire::listening());
    EXPECT_EQ(Pick({"pipewiresink", "fakesink"}, nullptr), "pipewiresink");
  }
  {
    const PipeWire server("");
    ASSERT_TRUE(server.started() && PipeWire::listening());
    EXPECT_EQ(Pick({"pipewiresink", "fakesink"}, nullptr), "pipewiresink");
    ForgetOutputs();
    EXPECT_EQ(Pick({"pipewiresink", "fakesink"}, nullptr), "fakesink");
  }
  // Gone altogether: it has to open all the same.
  EXPECT_EQ(Pick({"pipewiresink", "fakesink"}, nullptr), "fakesink");
}

// A pipeline that has loaded but not played, on a sink of its own.  The calls
// that used to hang run on a thread, which a hang leaves behind.
class LoadedPipeWireSink : public testing::TestWithParam<const char*> {};

TEST_P(LoadedPipeWireSink, DoesNotHang) {
  if (!Have("pipewiresink")) {
    GTEST_SKIP();
  }
  // Nothing links the stream without a session manager, so the stream's
  // format, and with it the hang, needs one.
  const PipeWire server(kNullSink);
  if (!server.started()) {
    GTEST_SKIP() << "no pipewire daemon";
  }
  ASSERT_TRUE(PipeWire::listening());
  const SessionManager manager;
  if (!manager.started()) {
    GTEST_SKIP() << "no wireplumber";
  }
  GstElement* pipeline = gst_pipeline_new(nullptr);
  GstElement* source = gst_element_factory_make("audiotestsrc", nullptr);
  GstElement* convert = gst_element_factory_make("audioconvert", nullptr);
  GstElement* sink = Make("pipewiresink", nullptr);
  ASSERT_TRUE(source && convert && sink);
  g_object_set(source, "wave", 4 /* silence */, "num-buffers", 200, nullptr);
  gst_bin_add_many(GST_BIN(pipeline), source, convert, sink, nullptr);
  ASSERT_TRUE(gst_element_link_many(source, convert, sink, nullptr));
  std::packaged_task<bool()> task([pipeline, what = std::string(GetParam())] {
    bool loaded = true;
    // Twice: a loop goes through READY, where the sink stops its pool.
    for (const GstState end : {GST_STATE_READY, GST_STATE_NULL}) {
      gst_element_set_state(pipeline, GST_STATE_PAUSED);
      loaded &=
          gst_element_get_state(pipeline, nullptr, nullptr, 5 * GST_SECOND) ==
          GST_STATE_CHANGE_SUCCESS;
      if (what == "StopBeforeLinked") {
        gst_element_set_state(pipeline, GST_STATE_READY);
      }
      // Time for the session manager to link the stream.
      g_usleep(G_USEC_PER_SEC / 2);
      if (what == "Seek") {
        gst_element_seek_simple(pipeline, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH,
                                GST_SECOND);
      }
      gst_element_set_state(pipeline, end);
    }
    return loaded;
  });
  auto done = task.get_future();
  std::thread(std::move(task)).detach();
  ASSERT_EQ(done.wait_for(std::chrono::seconds(8)), std::future_status::ready);
  EXPECT_TRUE(done.get());
  gst_object_unref(pipeline);
}

INSTANTIATE_TEST_SUITE_P(Pick,
                         LoadedPipeWireSink,
                         testing::Values("Seek", "Close", "StopBeforeLinked"),
                         [](const auto& test) {
                           return std::string(test.param);
                         });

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

// ALSA's null device keeps no time, and PipeWire's clock jumps after a pause.
// fakesink does not wait for the clock unless told to.  Named as the sink for
// a silent run, it would let audio run ahead of the picture.
TEST(MakeSink, SinkWaitsForTheClock) {
  GstElement* plain = gst_element_factory_make("fakesink", nullptr);
  ASSERT_NE(plain, nullptr);
  gboolean sync = TRUE;
  g_object_get(plain, "sync", &sync, nullptr);
  EXPECT_FALSE(sync) << "fakesink's default changed; the test proves nothing";
  gst_object_unref(plain);

  GstElement* made = Make("fakesink", nullptr);
  ASSERT_NE(made, nullptr);
  sync = FALSE;
  g_object_get(made, "sync", &sync, nullptr);
  EXPECT_TRUE(sync);
  gst_object_unref(gst_object_ref_sink(made));
}

TEST(MakeSink, UnknownElementIsNull) {
  EXPECT_EQ(Make("no-such-sink-element", nullptr), nullptr);
}

TEST(Timeline, FollowsOnUnlessTheStreamJumps) {
  video_player_linux::audio_sink::Timeline timeline;
  constexpr GstClockTime kMs = GST_MSECOND;
  EXPECT_EQ(timeline.Start(1000 * kMs, 90 * kMs, true), 1000 * kMs);
  // Overlaps the one before.
  EXPECT_EQ(timeline.Start(1064 * kMs, 60 * kMs, false), 1090 * kMs);
  EXPECT_EQ(timeline.Start(1150 * kMs, 90 * kMs, false), 1150 * kMs);
  // A short gap.
  EXPECT_EQ(timeline.Start(1260 * kMs, 30 * kMs, false), 1260 * kMs);
  // A long gap, a seek to near the same place, and a step back.
  EXPECT_EQ(timeline.Start(3000 * kMs, 90 * kMs, false), 3000 * kMs);
  EXPECT_EQ(timeline.Start(3080 * kMs, 90 * kMs, true), 3080 * kMs);
  EXPECT_EQ(timeline.Start(1000 * kMs, 90 * kMs, false), 1000 * kMs);
}

TEST(CatchUp, LeavesOutWhatIsOverdue) {
  using video_player_linux::audio_sink::CatchUp;
  constexpr int kRate = 48000;
  constexpr gint64 kFrames = 960;  // 20 ms
  CatchUp catch_up;
  EXPECT_EQ(catch_up.Skip(-5 * GST_MSECOND, kFrames, kRate), 0);
  EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), 0);
  // The output has this much queued.
  EXPECT_EQ(catch_up.Skip(15 * GST_MSECOND, kFrames, kRate), 0);
  // 50 ms late: two whole buffers and half of the third.
  EXPECT_EQ(catch_up.Skip(50 * GST_MSECOND, kFrames, kRate), kFrames);
  EXPECT_EQ(catch_up.Skip(30 * GST_MSECOND, kFrames, kRate), kFrames);
  EXPECT_EQ(catch_up.Skip(10 * GST_MSECOND, kFrames, kRate), kFrames / 2);
  // On time: two more, for what the sink has queued.
  EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), kFrames);
  EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), kFrames);
  EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), 0);
  EXPECT_EQ(catch_up.Skip(10 * GST_MSECOND, kFrames, kRate), 0);
}

TEST(CatchUp, AddsUpWhatIsLetPass) {
  using video_player_linux::audio_sink::CatchUp;
  constexpr int kRate = 48000;
  constexpr gint64 kFrames = 960;  // 20 ms
  CatchUp catch_up;
  // Small ones do not count.
  for (int i = 0; i < 100; i++) {
    EXPECT_EQ(catch_up.Skip(4 * GST_MSECOND, kFrames, kRate), 0);
    EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), 0);
  }
  // Two of 15 ms pass, each counted once however many buffers it lasts.
  for (int i = 0; i < 2; i++) {
    EXPECT_EQ(catch_up.Skip(15 * GST_MSECOND, kFrames, kRate), 0);
    EXPECT_EQ(catch_up.Skip(12 * GST_MSECOND, kFrames, kRate), 0);
    EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), 0);
  }
  EXPECT_EQ(catch_up.Skip(15 * GST_MSECOND, kFrames, kRate), 0);
  EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), kFrames);
  EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), kFrames);
  EXPECT_EQ(catch_up.Skip(0, kFrames, kRate), 0);
}

TEST(NeedsSystemClock, AllButPulse) {
  EXPECT_FALSE(NeedsSystemClock("pulsesink"));
  EXPECT_TRUE(NeedsSystemClock("pipewiresink"));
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
