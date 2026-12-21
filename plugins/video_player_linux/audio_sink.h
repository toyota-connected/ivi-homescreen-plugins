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

}  // namespace video_player_linux::audio_sink
