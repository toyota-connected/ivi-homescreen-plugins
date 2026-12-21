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

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>

#include <glib-2.0/glib.h>
#include <gtest/gtest.h>

#include "glib/main_loop.h"

namespace {

using plugin_common_glib::MainLoop;

// The constructor is protected: plugins share one instance.  A test wants its
// own, to build and destroy.
class OwnedLoop : public MainLoop {
 public:
  OwnedLoop() = default;
};

std::atomic<int> g_criticals{0};

void CountCritical(const gchar* /* domain */,
                   GLogLevelFlags /* level */,
                   const gchar* /* message */,
                   gpointer /* user_data */) {
  ++g_criticals;
}

// Counts the GLib-CRITICAL messages logged while it is alive.
class CriticalCounter {
 public:
  CriticalCounter()
      : id_(g_log_set_handler("GLib",
                              G_LOG_LEVEL_CRITICAL,
                              CountCritical,
                              nullptr)) {
    g_criticals = 0;
  }
  ~CriticalCounter() { g_log_remove_handler("GLib", id_); }
  CriticalCounter(const CriticalCounter&) = delete;
  CriticalCounter& operator=(const CriticalCounter&) = delete;

  static int count() { return g_criticals; }

 private:
  guint id_;
};

// Destroys a loop on another thread, so a join that never returns fails the
// test where it would otherwise hang the run.  The thread is detached: a
// future from std::async would wait for it in its own destructor.
bool DestroysWithin(std::unique_ptr<OwnedLoop> loop,
                    const std::chrono::seconds limit) {
  const auto done = std::make_shared<std::promise<void>>();
  auto finished = done->get_future();
  std::thread([owned = std::move(loop), done]() mutable {
    owned.reset();
    done->set_value();
  }).detach();
  return finished.wait_for(limit) == std::future_status::ready;
}

TEST(MainLoop, ExitLogsNoGlibCritical) {
  const CriticalCounter counter;
  ASSERT_TRUE(
      DestroysWithin(std::make_unique<OwnedLoop>(), std::chrono::seconds(5)));
  EXPECT_EQ(CriticalCounter::count(), 0);
}

TEST(MainLoop, CounterSeesACritical) {
  const CriticalCounter counter;
  g_main_loop_quit(nullptr);
  EXPECT_EQ(CriticalCounter::count(), 1);
}

TEST(MainLoop, RunsSourcesOnTheDefaultContext) {
  const auto loop = std::make_unique<OwnedLoop>();
  std::promise<void> ran;
  g_idle_add(
      [](gpointer data) -> gboolean {
        static_cast<std::promise<void>*>(data)->set_value();
        return G_SOURCE_REMOVE;
      },
      &ran);
  EXPECT_EQ(ran.get_future().wait_for(std::chrono::seconds(5)),
            std::future_status::ready);
}

// The destructor may run before the thread has reached its first iteration,
// or while it is blocked in one.  Neither may hang.
TEST(MainLoop, DestroyedAtOnceManyTimes) {
  const CriticalCounter counter;
  for (int i = 0; i < 200; ++i) {
    ASSERT_TRUE(
        DestroysWithin(std::make_unique<OwnedLoop>(), std::chrono::seconds(5)))
        << "round " << i;
  }
  EXPECT_EQ(CriticalCounter::count(), 0);
}

TEST(MainLoop, ExitLoopThenDestroy) {
  auto loop = std::make_unique<OwnedLoop>();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  loop->ExitLoop();
  loop->ExitLoop();
  EXPECT_TRUE(DestroysWithin(std::move(loop), std::chrono::seconds(5)));
}

}  // namespace
