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
// one node that says it is a camera.
class Server {
 public:
  Server() {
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
]
context.objects = [ { factory = adapter args = {
  factory.name = support.null-audio-sink node.name = camera
  media.class = Video/Source } } ]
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
