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
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

#include <gst/audio/audio.h>
#include <gst/base/gstbasesink.h>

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
  // When each sound server was last seen, or taken, to have an output.
  std::map<std::string, std::chrono::steady_clock::time_point> outputs;
};

Running& GetRunning() {
  static auto* running = new Running;
  return *running;
}

std::atomic<bool> g_local_unusable{false};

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

// pipewiresink negotiates on PipeWire's loop thread, which waits there, holding
// the loop, while the sink's buffer pool is stopped.  The sink starts the pool
// with the first buffer it plays and stops it in READY.  A seek or a state
// change meanwhile waits for the loop, and the two block each other for good:
// https://gitlab.freedesktop.org/pipewire/pipewire/-/issues/5171
// This subclass starts the pool before the sink connects, and again in READY.
constexpr char kState[] = "video-player-state";

struct PipeWireState {
  ~PipeWireState() { gst_clear_object(&pool); }
  GstBufferPool* pool{};
  // Since the last time in READY.
  std::atomic<bool> rendered{};
  // The streaming thread's.
  GstAudioInfo audio{};
  Timeline timeline;
  CatchUp catch_up;
};

PipeWireState* StateOf(gpointer sink) {
  return static_cast<PipeWireState*>(g_object_get_data(G_OBJECT(sink), kState));
}

GstElementClass* ParentClass(gpointer sink) {
  return GST_ELEMENT_CLASS(g_type_class_peek_parent(G_OBJECT_GET_CLASS(sink)));
}

void StartPool(GstElement* sink) {
  GstBufferPool* pool = StateOf(sink)->pool;
  if (!pool) {
    return;  // never had caps
  }
  if (!gst_buffer_pool_set_active(pool, TRUE)) {
    ihs::log::warn("[VideoPlayer] cannot start pipewiresink's buffer pool");
    return;
  }
  // Wake the loop thread.  A started pool does so only if it had stopped
  // fully, and not if the thread had checked it but was not waiting yet; with
  // the lock taken once, it is.
  GST_OBJECT_LOCK(pool);
  GST_OBJECT_UNLOCK(pool);
  g_signal_emit_by_name(pool, "activated");
}

gboolean PipeWireSetCaps(GstBaseSink* sink, GstCaps* caps) {
  // Larger than decoders' buffers.  The sink splits one that does not fit.
  constexpr guint kFrames = 4096;
  GstAudioInfo audio;
  const bool is_audio = gst_audio_info_from_caps(&audio, caps);
  if (is_audio) {
    StateOf(sink)->audio = audio;
  }
  // The sink offers its pool only until the first audio caps; keep it.
  if (!StateOf(sink)->pool && is_audio) {
    GstBufferPool* pool = nullptr;
    GstQuery* query = gst_query_new_allocation(caps, TRUE);
    if (GST_BASE_SINK_GET_CLASS(sink)->propose_allocation(sink, query) &&
        gst_query_get_n_allocation_pools(query) > 0) {
      gst_query_parse_nth_allocation_pool(query, 0, &pool, nullptr, nullptr,
                                          nullptr);
    }
    gst_query_unref(query);
    if (pool) {
      GstStructure* config = gst_buffer_pool_get_config(pool);
      guint min = 0;
      guint max = 0;
      gst_buffer_pool_config_get_params(config, nullptr, nullptr, &min, &max);
      gst_buffer_pool_config_set_params(
          config, caps,
          kFrames * static_cast<guint>(GST_AUDIO_INFO_BPF(&audio)), min, max);
      gst_buffer_pool_set_config(pool, config);
      StateOf(sink)->pool = pool;
    }
  }
  StartPool(GST_ELEMENT(sink));
  return GST_BASE_SINK_CLASS(ParentClass(sink))->set_caps(sink, caps);
}

// When what starts at |start| is due by the pipeline's running time, in ns, as
// the base class reckons it; -1 when it has no such time.
gint64 DueTime(GstBaseSink* sink, const GstClockTime start) {
  const GstClockTime time =
      gst_segment_to_running_time(&sink->segment, GST_FORMAT_TIME, start);
  if (!GST_CLOCK_TIME_IS_VALID(time)) {
    return -1;
  }
  return std::max<gint64>(
      0, static_cast<gint64>(time + gst_base_sink_get_latency(sink)) +
             gst_base_sink_get_ts_offset(sink));
}

// How long after its time what starts at |start| comes, in ns; negative when it
// is early.
gint64 Lateness(GstBaseSink* sink, const GstClockTime start) {
  const gint64 due = DueTime(sink, start);
  GstClock* clock = gst_element_get_clock(GST_ELEMENT(sink));
  if (!clock) {
    return 0;
  }
  const auto now = GST_CLOCK_DIFF(gst_element_get_base_time(GST_ELEMENT(sink)),
                                  gst_clock_get_time(clock));
  gst_object_unref(clock);
  return due < 0 ? 0 : now - due;
}

// Waits until |buffer|, which starts at |start|, is due, as the base class does
// before it renders one. gst_base_sink_wait() would not do: a pause during it
// never completes.
GstFlowReturn WaitUntilDue(GstBaseSink* sink,
                           GstBuffer* buffer,
                           const GstClockTime start) {
  const gint64 due = DueTime(sink, start);
  while (true) {
    const GstFlowReturn result =
        gst_base_sink_do_preroll(sink, GST_MINI_OBJECT_CAST(buffer));
    if (result != GST_FLOW_OK || due < 0) {
      return result;
    }
    const GstClockReturn waited =
        gst_base_sink_wait_clock(sink, static_cast<GstClockTime>(due), nullptr);
    if (sink->flushing) {
      return GST_FLOW_FLUSHING;
    }
    if (waited != GST_CLOCK_UNSCHEDULED) {
      return GST_FLOW_OK;
    }
  }
}

GstClockTime TimeOf(const gint64 frames, const int rate) {
  return gst_util_uint64_scale_int(static_cast<guint64>(frames), GST_SECOND,
                                   rate);
}

// |count| frames of |buffer|, which starts at |start|, from frame |from| on.
GstBuffer* Part(GstBuffer* buffer,
                const GstClockTime start,
                const GstAudioInfo& audio,
                const gint64 from,
                const gint64 count) {
  GstBuffer* part = gst_audio_buffer_truncate(
      gst_buffer_ref(buffer), GST_AUDIO_INFO_BPF(&audio),
      static_cast<gsize>(from), static_cast<gsize>(count));
  // That leaves out the times, not knowing the rate.
  part = gst_buffer_make_writable(part);
  GST_BUFFER_PTS(part) = start + TimeOf(from, GST_AUDIO_INFO_RATE(&audio));
  GST_BUFFER_DURATION(part) = TimeOf(count, GST_AUDIO_INFO_RATE(&audio));
  return part;
}

// While nothing comes, the output plays silence.  The sink then queues what is
// overdue behind it, and the sound stays late by as much for good, while the
// picture goes by the clock.  So leave out what should have been heard by now.
GstFlowReturn RenderInTime(GstBaseSink* sink,
                           GstBuffer* buffer,
                           const GstClockTime start) {
  PipeWireState* const state = StateOf(sink);
  const auto render = GST_BASE_SINK_CLASS(ParentClass(sink))->render;
  const int rate = GST_AUDIO_INFO_RATE(&state->audio);
  const int bytes = GST_AUDIO_INFO_BPF(&state->audio);
  const auto frames = static_cast<gint64>(gst_buffer_get_size(buffer)) / bytes;
  const gint64 skip = state->catch_up.Skip(Lateness(sink, start), frames, rate);
  if (skip == 0) {
    return render(sink, buffer);
  }
  IHS_DEBUG("[VideoPlayer] the sound is late; leaving out {} ms",
            skip * 1000 / rate);
  if (skip >= frames) {
    return GST_FLOW_OK;
  }
  GstBuffer* rest = Part(buffer, start, state->audio, skip, frames - skip);
  const GstFlowReturn result = render(sink, rest);
  gst_buffer_unref(rest);
  return result;
}

GstFlowReturn PipeWireRender(GstBaseSink* sink, GstBuffer* buffer) {
  // What AAC has.  When the whole process is held up, what the sink has queued
  // waits as well, and that does not show in how late the next buffer is: with
  // the 96 ms buffers of some files the sound still fell behind.  So hand over
  // no more than this at once.
  constexpr gint64 kPiece = 1024;
  PipeWireState* const state = StateOf(sink);
  state->rendered = true;
  const int bytes = GST_AUDIO_INFO_BPF(&state->audio);
  if (GST_AUDIO_INFO_RATE(&state->audio) <= 0 || bytes <= 0 ||
      !GST_BUFFER_PTS_IS_VALID(buffer)) {
    return GST_BASE_SINK_CLASS(ParentClass(sink))->render(sink, buffer);
  }
  const auto frames = static_cast<gint64>(gst_buffer_get_size(buffer)) / bytes;
  const int rate = GST_AUDIO_INFO_RATE(&state->audio);
  const GstClockTime start = state->timeline.Start(
      GST_BUFFER_PTS(buffer), TimeOf(frames, rate),
      GST_BUFFER_FLAG_IS_SET(buffer, GST_BUFFER_FLAG_DISCONT));
  if (frames <= 2 * kPiece) {
    return RenderInTime(sink, buffer, start);
  }
  GstFlowReturn result = GST_FLOW_OK;
  for (gint64 at = 0; at < frames && result == GST_FLOW_OK; at += kPiece) {
    const GstClockTime piece_start = start + TimeOf(at, rate);
    GstBuffer* piece =
        Part(buffer, start, state->audio, at, std::min(kPiece, frames - at));
    if (at != 0) {  // the base class has waited for the first
      result = WaitUntilDue(sink, piece, piece_start);
    }
    if (result == GST_FLOW_OK) {
      result = RenderInTime(sink, piece, piece_start);
    }
    gst_buffer_unref(piece);
  }
  return result;
}

// The sink reports a lost output when its buffers go while the pool runs.  They
// also go when the stream renegotiates, as after a loop, or closes; the sink
// tells by the pool, which without this class runs only once it has rendered.
gboolean PipeWirePostMessage(GstElement* sink, GstMessage* message) {
  if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR &&
      !StateOf(sink)->rendered) {
    GError* error = nullptr;
    gst_message_parse_error(message, &error, nullptr);
    const bool buffers_gone = g_error_matches(error, GST_RESOURCE_ERROR,
                                              GST_RESOURCE_ERROR_NOT_FOUND);
    g_error_free(error);
    if (buffers_gone) {
      gst_message_unref(message);
      return TRUE;
    }
  }
  return ParentClass(sink)->post_message(sink, message);
}

GstStateChangeReturn PipeWireChangeState(GstElement* sink,
                                         GstStateChange transition) {
  const GstStateChangeReturn result =
      ParentClass(sink)->change_state(sink, transition);
  if (transition == GST_STATE_CHANGE_PAUSED_TO_READY) {
    StateOf(sink)->rendered = false;
    StartPool(sink);
  }
  return result;
}

GstElement* MakePipeWireSink(const char* name) {
  static const GType type = [] {
    GstElement* sink = gst_element_factory_make("pipewiresink", nullptr);
    if (!sink) {
      return G_TYPE_INVALID;
    }
    GTypeQuery parent;
    g_type_query(G_OBJECT_TYPE(sink), &parent);
    gst_object_unref(sink);
    return g_type_register_static_simple(
        parent.type, "VideoPlayerPipeWireSink", parent.class_size,
        [](gpointer klass, gpointer /* data */) {
          GST_ELEMENT_CLASS(klass)->change_state = PipeWireChangeState;
          GST_ELEMENT_CLASS(klass)->post_message = PipeWirePostMessage;
          GST_BASE_SINK_CLASS(klass)->render = PipeWireRender;
          GST_BASE_SINK_CLASS(klass)->set_caps = PipeWireSetCaps;
        },
        parent.instance_size, nullptr, static_cast<GTypeFlags>(0));
  }();
  if (type == G_TYPE_INVALID) {
    return nullptr;
  }
  auto* sink = GST_ELEMENT(g_object_new(type, "name", name, nullptr));
  g_object_set_data_full(
      G_OBJECT(sink), kState, new PipeWireState,
      [](gpointer state) { delete static_cast<PipeWireState*>(state); });
  return sink;
}

// Whether |name| is a sound server's sink and the server has no output.  Such a
// sink opens, and then holds the pipeline for good or fails once it plays.
bool ServerHasNoOutput(const std::string& name) {
  const char* provider_name = nullptr;
  if (name == "pipewiresink") {
    provider_name = "pipewiredeviceprovider";
  } else if (name == "pulsesink") {
    provider_name = "pulsedeviceprovider";
  } else {
    return false;
  }
  GstDeviceProvider* provider =
      gst_device_provider_factory_get_by_name(provider_name);
  if (!provider) {
    return false;  // cannot tell
  }
  GList* devices = gst_device_provider_get_devices(provider);
  bool output = false;
  for (const GList* l = devices; l; l = l->next) {
    output =
        output || gst_device_has_classes(GST_DEVICE(l->data), "Audio/Sink");
  }
  g_list_free_full(devices, gst_object_unref);
  gst_object_unref(provider);
  return !output;
}

// Whether the server behind |name| had an output moments ago.  Asking also
// binds WirePlumber's metadata, on the connection that all the sinks here
// share.  If WirePlumber is just setting up the stream of one of them, the
// PipeWire server makes each wait for the other, and no one else can connect:
// of videos started together, a later one played without sound.
// https://gitlab.freedesktop.org/pipewire/pipewire/-/work_items/5669
bool HadOutput(const std::string& name) {
  constexpr std::chrono::seconds kRecent{5};
  Running& running = GetRunning();
  std::lock_guard lock(running.mutex);
  const auto it = running.outputs.find(name);
  return it != running.outputs.end() &&
         std::chrono::steady_clock::now() - it->second < kRecent;
}

gpointer Run(gpointer data) {
  const std::unique_ptr<std::shared_ptr<Probe>> holder(
      static_cast<std::shared_ptr<Probe>*>(data));
  const std::shared_ptr<Probe>& probe = *holder;
  // READY opens the device or connects to the server.  Closing it counts too:
  // pipewiresink opens on a server that never answers, and hangs here.
  const bool opened =
      gst_element_set_state(probe->element, GST_STATE_READY) !=
          GST_STATE_CHANGE_FAILURE &&
      !IsEmptyAutoSink(probe->name, probe->element) &&
      (HadOutput(probe->name) || !ServerHasNoOutput(probe->name));
  gst_element_set_state(probe->element, GST_STATE_NULL);
  gst_object_unref(probe->element);
  {
    std::lock_guard lock(GetRunning().mutex);
    GetRunning().probes.erase(probe->name);
    if (opened) {
      // From now: the sink that follows is set up next.
      GetRunning().outputs[probe->name] = std::chrono::steady_clock::now();
    } else {
      GetRunning().outputs.erase(probe->name);
    }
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

GstClockTime Timeline::Start(const GstClockTime time,
                             const GstClockTime duration,
                             const bool discont) {
  const bool overlaps = !discont && GST_CLOCK_TIME_IS_VALID(end_) &&
                        end_ > time && GST_CLOCK_DIFF(time, end_) < kJump;
  const GstClockTime start = overlaps ? end_ : time;
  end_ = start + duration;
  return start;
}

gint64 CatchUp::Skip(const gint64 late, const gint64 frames, const int rate) {
  if (late > kDelay) {
    delay_ = std::max(delay_, late);
  } else if (late <= kOnTime) {
    passed_ += std::exchange(delay_, 0);
  }
  if (late > kLetPass || passed_ > kLetPassInAll) {
    drain_ = kQueued;
    passed_ = 0;
  }
  if (drain_ <= 0) {
    return 0;
  }
  delay_ = 0;  // made up for below
  // Until on time, not only below what is let pass: that would leave the rest
  // behind each time.
  if (late > kOnTime) {
    return std::min(frames, static_cast<gint64>(gst_util_uint64_scale_int(
                                static_cast<guint64>(late), rate, GST_SECOND)));
  }
  // Whole buffers, as the rest of one would come before its time.
  drain_ -= static_cast<gint64>(gst_util_uint64_scale_int(
      static_cast<guint64>(frames), GST_SECOND, rate));
  return frames;
}

std::vector<std::string> Candidates(const char* first) {
  std::vector<std::string> names = {"pipewiresink", "pulsesink", "alsasink",
                                    "autoaudiosink"};
  if (first && *first) {
    names.erase(std::remove(names.begin(), names.end(), first), names.end());
    names.insert(names.begin(), first);
  }
  return names;
}

void NoteLocalUnusable(const bool unusable) {
  g_local_unusable = unusable;
}

void ForgetOutputs() {
  Running& running = GetRunning();
  std::lock_guard lock(running.mutex);
  running.outputs.clear();
}

std::string Pick(const std::vector<std::string>& names,
                 const char* device,
                 const gint64 timeout_us) {
  for (const std::string& name : names) {
    if (g_local_unusable && !IsSoundServer(name)) {
      continue;
    }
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
      name == "pipewiresink"
          ? MakePipeWireSink("real-audiosink")
          : gst_element_factory_make(name.c_str(), "real-audiosink");
  if (element && device &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(element), "device")) {
    g_object_set(element, "device", device, nullptr);
  }
  // A sink that does not wait for the clock takes audio as fast as it is
  // decoded: fakesink, named for a silent test.  The pipeline then reports the
  // audio's position, minutes ahead of the picture or already at the end.
  // The sinks for real devices wait already.
  if (element &&
      g_object_class_find_property(G_OBJECT_GET_CLASS(element), "sync")) {
    g_object_set(element, "sync", TRUE, nullptr);
  }
  return element;
}

bool IsSoundServer(const std::string& name) {
  return name == "pipewiresink" || name == "pulsesink";
}

bool NeedsSystemClock(const std::string& name) {
  return name != "pulsesink";
}

}  // namespace video_player_linux::audio_sink
