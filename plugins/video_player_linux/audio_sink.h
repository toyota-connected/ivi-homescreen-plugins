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

#pragma once

#include <gst/gst.h>

#include <string>
#include <vector>

namespace video_player_linux::audio_sink {

// How long a sink may take to open and close before it is given up on.  A
// working one takes milliseconds; a server that accepts the connection and
// never answers holds the caller for 30 seconds.
constexpr gint64 kProbeTimeoutUs = G_USEC_PER_SEC;

// The sink elements to try, best first.  |first| (may be null) goes in front.
std::vector<std::string> Candidates(const char* first);

// The first of |names| that opens and has an output to play to, or an empty
// string.  Each is tried on a thread of its own for |timeout_us|.  |device|
// (may be null) is set on sinks that have the property.  A sound server that
// had an output in the last few seconds is taken to have one still.
std::string Pick(const std::vector<std::string>& names,
                 const char* device,
                 gint64 timeout_us = kProbeTimeoutUs);

// Has the next Pick ask the sound servers again whether they have an output.
void ForgetOutputs();

// A new |name| element with |device| set, floating; null if there is none.
// It waits for the clock, whatever the element's default: see fakesink.
GstElement* Make(const std::string& name, const char* device);

// Notes whether the local audio device, under every sink that is not a sound
// server's, is of no use: it failed, or plays to nothing, as ALSA's null device
// does, which takes samples as fast as they come.  Pick passes over those sinks
// meanwhile.
void NoteLocalUnusable(bool unusable);

// Whether playback with this sink should be paced by the system clock.  All but
// pulsesink: ALSA may be set up to play to nothing, which takes samples as fast
// as they come, and a video paced by that runs several times too fast.  The
// clock of pipewiresink can jump: before PipeWire 1.6 when the output was idle,
// and from 1.6 on after a pause while another program kept the output running.
// The clip then skips ahead, or stalls.
bool NeedsSystemClock(const std::string& name);

// Whether |name| plays to a sound server.
bool IsSoundServer(const std::string& name);

// When each buffer of a stream starts.  At speeds other than 1 scaletempo's
// times overlap, by 20 ms and more, and by over 100 ms after a seek at half
// speed, though its sound is continuous.  Streaming thread.
class Timeline {
 public:
  // The start of a buffer said to start at |time|: the end of the one before if
  // that is later, unless the stream jumps back.
  GstClockTime Start(GstClockTime time, GstClockTime duration, bool discont);

 private:
  // More than scaletempo's times overlap.
  static constexpr gint64 kJump = 500 * GST_MSECOND;

  GstClockTime end_{GST_CLOCK_TIME_NONE};
};

// How much of the sound to leave out when it comes too late to be heard in
// time.  Streaming thread.
class CatchUp {
 public:
  // The frames to leave out at the start of a buffer of |frames| that comes
  // |late| ns after its time; negative when it is early.
  gint64 Skip(gint64 late, gint64 frames, int rate);

 private:
  // Up to this much late nothing is left out at once.  The output has about as
  // much queued, and a gap would be heard for nothing.
  static constexpr gint64 kLetPass = 20 * GST_MSECOND;
  // The output may have run dry all the same, and the sound is then behind for
  // good.  That does not show here, so delays let pass are added up to this.
  static constexpr gint64 kLetPassInAll = 40 * GST_MSECOND;
  // Shorter ones are the usual unsteadiness of a busy system.
  static constexpr gint64 kDelay = 5 * GST_MSECOND;
  // Late by no more than this is on time.
  static constexpr gint64 kOnTime = 2 * GST_MSECOND;
  // What the sink may still have queued from before a delay.  It is heard first
  // and would hold back all that follows, a little more with each delay, so as
  // much is left out once on time, for the queue to run empty.
  static constexpr gint64 kQueued = 40 * GST_MSECOND;

  // Left to leave out for that; above 0 from when the sound is found late.
  gint64 drain_{0};
  // The present delay at its most, and the sum of those let pass.
  gint64 delay_{0};
  gint64 passed_{0};
};

}  // namespace video_player_linux::audio_sink
