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

#include "audio_sink.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>

#include <plugins/common/logging.h>

namespace video_player_linux::audio_sink {

namespace {

struct Probe {
  std::string name;
  GstElement* element{};  // owned by the thread
  std::chrono::steady_clock::time_point deadline;
  std::mutex mutex;
  std::condition_variable changed;
  bool done{};
  bool opened{};
  bool warned{};
};

// The probes still running, by sink name.  A player created while one hangs
// shares it rather than start, and wait for, another.  Never destroyed: a
// hung probe may outlive main().
struct Running {
  std::mutex mutex;
  std::map<std::string, std::shared_ptr<Probe>> probes;
};

Running& GetRunning() {
  static auto* running = new Running;
  return *running;
}

// autoaudiosink opens even when it finds no device: it then holds a fakesink,
// which keeps no time and never looks for a device again.
bool IsEmptyAutoSink(const std::string& name, GstElement* element) {
  if (name != "autoaudiosink" || !GST_IS_BIN(element)) {
    return false;
  }
  bool fake = false;
  GST_OBJECT_LOCK(element);
  for (const GList* l = GST_BIN_CHILDREN(element); l; l = l->next) {
    const GstElementFactory* factory =
        gst_element_get_factory(GST_ELEMENT(l->data));
    fake = fake ||
           (factory && g_strcmp0(GST_OBJECT_NAME(factory), "fakesink") == 0);
  }
  GST_OBJECT_UNLOCK(element);
  return fake;
}

gpointer Run(gpointer data) {
  const std::unique_ptr<std::shared_ptr<Probe>> holder(
      static_cast<std::shared_ptr<Probe>*>(data));
  const std::shared_ptr<Probe>& probe = *holder;
  // READY opens the device or connects to the server.  Closing it counts too:
  // pipewiresink opens on a server that never answers, and hangs here.
  const bool opened = gst_element_set_state(probe->element, GST_STATE_READY) !=
                          GST_STATE_CHANGE_FAILURE &&
                      !IsEmptyAutoSink(probe->name, probe->element);
  gst_element_set_state(probe->element, GST_STATE_NULL);
  gst_object_unref(probe->element);
  {
    std::lock_guard lock(GetRunning().mutex);
    GetRunning().probes.erase(probe->name);
  }
  {
    std::lock_guard lock(probe->mutex);
    probe->opened = opened;
    probe->done = true;
  }
  probe->changed.notify_all();
  return nullptr;
}

// The probe of |name| that is running, or a new one; null if there is no such
// element.
std::shared_ptr<Probe> Start(const std::string& name,
                             const char* device,
                             const gint64 timeout_us) {
  Running& running = GetRunning();
  std::lock_guard lock(running.mutex);
  if (const auto it = running.probes.find(name); it != running.probes.end()) {
    return it->second;
  }
  GstElement* element = Make(name, device);
  if (!element) {
    return nullptr;
  }
  auto probe = std::make_shared<Probe>();
  probe->name = name;
  probe->element = GST_ELEMENT(gst_object_ref_sink(element));
  probe->deadline =
      std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
  auto holder = std::make_unique<std::shared_ptr<Probe>>(probe);
  GThread* thread = g_thread_try_new("audio-probe", Run, holder.get(), nullptr);
  if (!thread) {
    gst_object_unref(element);
    return nullptr;
  }
  [[maybe_unused]] const auto* taken = holder.release();
  g_thread_unref(thread);
  running.probes.emplace(name, probe);
  return probe;
}

}  // namespace

std::vector<std::string> Candidates(const char* first) {
  std::vector<std::string> names = {"pipewiresink", "pulsesink", "alsasink",
                                    "autoaudiosink"};
  if (first && *first) {
    names.erase(std::remove(names.begin(), names.end(), first), names.end());
    names.insert(names.begin(), first);
  }
  return names;
}

std::string Pick(const std::vector<std::string>& names,
                 const char* device,
                 const gint64 timeout_us) {
  for (const std::string& name : names) {
    const std::shared_ptr<Probe> probe = Start(name, device, timeout_us);
    if (!probe) {
      IHS_DEBUG("[VideoPlayer] audio sink {} unavailable", name);
      continue;
    }
    std::unique_lock lock(probe->mutex);
    if (!probe->changed.wait_until(lock, probe->deadline,
                                   [&] { return probe->done; })) {
      if (!probe->warned) {
        probe->warned = true;
        ihs::log::warn("[VideoPlayer] audio sink {} does not respond", name);
      }
      continue;
    }
    if (probe->opened) {
      return name;
    }
    IHS_DEBUG("[VideoPlayer] audio sink {} does not open", name);
  }
  return {};
}

GstElement* Make(const std::string& name, const char* device) {
  GstElement* element =
      gst_element_factory_make(name.c_str(), "real-audiosink");
  if (element && device &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(element), "device")) {
    g_object_set(element, "device", device, nullptr);
  }
  return element;
}

bool NeedsSystemClock(const std::string& name) {
  return name != "pipewiresink" && name != "pulsesink";
}

}  // namespace video_player_linux::audio_sink
