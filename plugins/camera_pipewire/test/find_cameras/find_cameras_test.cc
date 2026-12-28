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

// Runs with no PipeWire server, one of its own or one that never answers, all
// in a private XDG_RUNTIME_DIR.  Nothing here can reach the real one or a
// camera.

#include "pipewire_graph.h"

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace {

std::filesystem::path g_dir;  // NOLINT

// A PipeWire daemon with no session manager, so it opens no hardware, and with
// one node that says it is a camera.  |modules| and |objects| are added to
// its own.
class Server {
 public:
  explicit Server(const std::string& modules = "",
                  const std::string& objects = "") {
    const std::string conf = (g_dir / "pipewire.conf").string();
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
)" << modules << R"(
]
context.objects = [ { factory = adapter args = {
  factory.name = support.null-audio-sink node.name = camera
  media.class = Video/Source } }
)" << objects << R"(
]
)";
    pid_ = fork();
    if (pid_ == 0) {
      execlp("pipewire", "pipewire", "-c", conf.c_str(), nullptr);
      _exit(127);
    }
    for (int i = 0; i < 100 && !listening(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }
  ~Server() {
    kill(pid_, SIGTERM);
    waitpid(pid_, nullptr, 0);
    std::filesystem::remove(g_dir / "pipewire-0");
  }
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;
  [[nodiscard]] static bool listening() {
    return std::filesystem::exists(g_dir / "pipewire-0");
  }

 private:
  pid_t pid_{};
};

TEST(FindCameras, AtOnceWithAServer) {
  const Server server;
  if (!Server::listening()) {
    GTEST_SKIP() << "no pipewire to run";
  }
  for (int i = 0; i < 20; ++i) {
    pipewire_graph graph;
    ASSERT_TRUE(graph.initialize());
    ASSERT_TRUE(graph.waitForFirstList());
    const auto cameras = graph.getCameraNodes();
    ASSERT_EQ(cameras.size(), 1U);
    // It answers, but what it offers is sound.
    const auto offers = graph.getCameraOffers(cameras[0].id);
    ASSERT_TRUE(offers);
    EXPECT_TRUE(offers->empty());
    EXPECT_FALSE(graph.getCameraOffers(cameras[0].id + 1000));
  }
}

TEST(FindCameras, WhenTheServerStartsLater) {
  pipewire_graph graph;
  EXPECT_FALSE(graph.initialize());
  EXPECT_FALSE(graph.initialize());
  EXPECT_FALSE(graph.waitForFirstList());
  EXPECT_TRUE(graph.getCameraNodes().empty());

  const Server server;
  if (!Server::listening()) {
    GTEST_SKIP() << "no pipewire to run";
  }
  EXPECT_TRUE(graph.initialize());
  EXPECT_TRUE(graph.waitForFirstList());
  EXPECT_EQ(graph.getCameraNodes().size(), 1U);
}

TEST(FindCameras, OnceAfterAStop) {
  const Server server;
  if (!Server::listening()) {
    GTEST_SKIP() << "no pipewire to run";
  }
  pipewire_graph graph;
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(graph.initialize());
    ASSERT_TRUE(graph.waitForFirstList());
    EXPECT_EQ(graph.getCameraNodes().size(), 1U);
    graph.shutdown();
    EXPECT_TRUE(graph.getCameraNodes().empty());
  }
}

TEST(FindCameras, AgainWhenTheServerRestarts) {
  pipewire_graph graph;
  {
    const Server server;
    if (!Server::listening()) {
      GTEST_SKIP() << "no pipewire to run";
    }
    ASSERT_TRUE(graph.initialize());
    ASSERT_TRUE(graph.waitForFirstList());
    EXPECT_FALSE(graph.lost());
  }
  for (int i = 0; i < 100 && !graph.lost(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(graph.lost());
  graph.shutdown();
  EXPECT_FALSE(graph.initialize());

  const Server server;
  EXPECT_TRUE(graph.initialize());
  EXPECT_FALSE(graph.lost());
  EXPECT_TRUE(graph.waitForFirstList());
  EXPECT_EQ(graph.getCameraNodes().size(), 1U);
}

// What the server's command-line tools run, with this test's server.
bool RunTool(const std::string& command) {
  return std::system((command + " > /dev/null 2>&1").c_str()) == 0;
}

template <typename Done>
bool WaitFor(Done done) {
  for (int i = 0; i < 100 && !done(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return done();
}

// A sink with ports and a link between two of them; then the link goes, and
// the ports are replaced.  Nothing else is done by the server, so what goes
// is only what is removed.
TEST(FindCameras, ForgetsPortsAndLinksThatGo) {
  const Server server(R"({ name = libpipewire-module-link-factory })",
                      R"({ factory = adapter args = {
  factory.name = support.null-audio-sink node.name = sink
  media.class = Audio/Sink audio.position = [ FL FR ] } })");
  if (!Server::listening() || !RunTool("pw-cli --version") ||
      !RunTool("pw-link --version")) {
    GTEST_SKIP() << "no pipewire, pw-cli or pw-link to run";
  }
  pipewire_graph graph;
  ASSERT_TRUE(graph.initialize());
  ASSERT_TRUE(graph.waitForFirstList());
  uint32_t sink = 0;
  for (const auto& node : graph.getAllNodes()) {
    if (node.name == "sink") {
      sink = node.id;
    }
  }
  ASSERT_NE(sink, 0U);
  ASSERT_TRUE(graph.getNodeById(sink).has_value());
  EXPECT_FALSE(graph.getNodeById(sink + 1000).has_value());

  // What a session manager does: ports to play to, and their monitors.
  const std::string format =
      "format: { mediaType: audio, mediaSubtype: raw, format: F32P, "
      "rate: 48000, channels: 2, position: [ FL, FR ] }";
  const std::string set = "pw-cli s " + std::to_string(sink) + " PortConfig ";
  ASSERT_TRUE(RunTool(set + "'{ direction: Input, mode: dsp, monitor: true, " +
                      format + " }'"));
  ASSERT_TRUE(WaitFor([&] { return graph.getPortsForNode(sink).size() == 4; }));

  ASSERT_TRUE(RunTool("pw-link sink:monitor_FL sink:playback_FL"));
  ASSERT_TRUE(WaitFor([&] { return graph.getActiveLinks().size() == 1; }));
  ASSERT_TRUE(RunTool("pw-link -d sink:monitor_FL sink:playback_FL"));
  EXPECT_TRUE(WaitFor([&] { return graph.getActiveLinks().empty(); }));

  // Fewer ports, none of them the old ones.
  ASSERT_TRUE(RunTool(set +
                      "'{ direction: Input, mode: convert, monitor: false, " +
                      format + " }'"));
  EXPECT_TRUE(WaitFor([&] {
    const auto ports = graph.getPortsForNode(sink);
    return !ports.empty() && ports.size() < 4;
  }));
  EXPECT_EQ(graph.getNodeCount(), graph.getAllNodes().size());
}

TEST(FindCameras, TakesOnlyWholeIds) {
  const spa_dict_item items[] = {
      SPA_DICT_ITEM_INIT("id", "42"),
      SPA_DICT_ITEM_INIT("zero", "0"),
      SPA_DICT_ITEM_INIT("max", "4294967295"),
      SPA_DICT_ITEM_INIT("too_big", "4294967296"),
      SPA_DICT_ITEM_INIT("negative", "-1"),
      SPA_DICT_ITEM_INIT("word", "camera"),
      SPA_DICT_ITEM_INIT("trailing", "7x"),
      SPA_DICT_ITEM_INIT("space", " 7"),
      SPA_DICT_ITEM_INIT("empty", ""),
  };
  const spa_dict props = SPA_DICT_INIT_ARRAY(items);
  EXPECT_EQ(pipewire_graph::getIdProperty(&props, "id"), 42U);
  EXPECT_EQ(pipewire_graph::getIdProperty(&props, "zero"), 0U);
  EXPECT_EQ(pipewire_graph::getIdProperty(&props, "max"), 4294967295U);
  for (const char* key : {"too_big", "negative", "word", "trailing", "space",
                          "empty", "missing"}) {
    EXPECT_FALSE(pipewire_graph::getIdProperty(&props, key)) << key;
  }
}

TEST(FindCameras, DoesNotHangOnASilentServer) {
  const std::filesystem::path path = g_dir / "pipewire-0";
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  std::strncpy(address.sun_path, path.c_str(), sizeof(address.sun_path) - 1);
  const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  ASSERT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)),
            0);
  ASSERT_EQ(listen(fd, 8), 0);
  {
    pipewire_graph graph;
    const auto start = std::chrono::steady_clock::now();
    EXPECT_TRUE(graph.initialize());
    EXPECT_FALSE(graph.waitForFirstList());
    EXPECT_LT(std::chrono::steady_clock::now() - start,
              std::chrono::seconds(3));
    EXPECT_TRUE(graph.getCameraNodes().empty());
  }
  close(fd);
  std::filesystem::remove(path);
}

}  // namespace

int main(int argc, char** argv) {
  std::string dir =
      (std::filesystem::temp_directory_path() / "find-cameras-XXXXXX").string();
  if (!mkdtemp(dir.data())) {
    return 1;
  }
  g_dir = dir;
  setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
  unsetenv("PIPEWIRE_RUNTIME_DIR");
  unsetenv("PIPEWIRE_REMOTE");
  testing::InitGoogleTest(&argc, argv);
  const int result = RUN_ALL_TESTS();
  std::filesystem::remove_all(g_dir);
  return result;
}
