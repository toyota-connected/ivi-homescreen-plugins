/*
 * Copyright 2023-2024 Toyota Connected North America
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

#include "main_loop.h"

namespace plugin_common_glib {

MainLoop::MainLoop()
    : context_(g_main_context_default()),
      gthread_(std::make_unique<std::thread>(main_loop, this)) {}

MainLoop::~MainLoop() {
  if (gthread_ && gthread_->joinable()) {
    // The thread blocks in g_main_context_iteration(context_, TRUE), inside
    // ppoll, until glib has an event.  Without the flag and a wakeup the join
    // below hangs at atexit: the shared instance is destroyed by the C++
    // runtime after main() returns.
    ExitLoop();
    gthread_->join();
  }
}

void MainLoop::ExitLoop() {
  exit_loop_ = true;
  // A wakeup is kept until an iteration takes it, so it does not matter
  // whether the thread is about to test the flag or already blocked.
  g_main_context_wakeup(context_);
}

MainLoop& MainLoop::GetInstance() {
  static MainLoop sInstance;
  return sInstance;
}

void MainLoop::main_loop(const MainLoop* data) {
  while (!data->exit_loop_) {
    g_main_context_iteration(data->context_, TRUE);
  }
}

}  // namespace plugin_common_glib
