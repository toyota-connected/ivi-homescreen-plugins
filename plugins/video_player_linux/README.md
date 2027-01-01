# video_player_linux

This plugin is used with the pub.dev package `video_player`
https://pub.dev/packages/video_player

The app must also depend on the Dart side, `video_player_linux` in
tcna-packages.  Without it `video_player` has no Linux implementation and
`initialize()` fails with `UnimplementedError: init() has not been
implemented`.

```yaml
dependencies:
  video_player: ^2.8.6
  video_player_linux:
    git:
      url: https://github.com/toyota-connected/tcna-packages.git
      ref: v3.0
      path: packages/video_player/video_player_linux
```

## Runtime requirements

* gstreamer-1.0>=1.4, with gstreamer-video, -audio, -tag and -pbutils
* glib-2.0
* libudev
* EGL and GLESv2 (GLES 2.0 is enough; GLES 3.0 is used when present)

## Creating a player

Before a player is built the media is probed for its streams, size and tags.
A source that does not answer, such as an RTSP camera that is switched off,
takes 10 s to give up.  The probe runs on a thread of its own, so the app
keeps drawing and its other platform calls are answered meanwhile.

Probes run one at a time, in the order the players were created.  A player
created behind a source that does not answer waits for it.

If the Dart side starts over while a create is waiting (a hot restart), the
probe is abandoned and that create fails with `create_cancelled`.

This needs a shell that can hand work back to its platform thread
(`ihs_pv_post_platform_task`).  With one that cannot, create waits for the
probe on the platform thread, as it did before, and says so once in the log.

## Rendering paths

The plugin follows the shell's backend; there is nothing to configure.

* EGL backends (wayland-egl, drm-kms-egl, headless-egl): each frame is
  converted from NV12 to RGBA by a GL shader into a GL texture.  Works with
  any Flutter engine.
* Vulkan backends (wayland-vulkan, drm-kms-vulkan): a compute shader converts
  each NV12, column NV12 or I420 frame into a VkImage on the shell's device, handed to the
  engine as a `kFlutterDesktopGpuSurfaceTypeVkImage` texture.

A stream may change size, as adaptive streaming does.  Its frames are drawn at
their own size, and the GPU scales them to where the video is shown.

Brightness, contrast, saturation and hue (`setVideoBalance`) are applied in
the same conversion, on the GPU: they are folded into its color matrix, so they
cost nothing and the frame is never copied for them.  The results match
GStreamer's `videobalance`.  Two things to know:

* Where the driver converts an imported frame itself (an external texture on
  an i.MX 8M Plus), it has clipped strongly saturated colors before the
  settings apply, so those differ a little from the other paths.
* On the Vulkan backends a hue takes a second shader, used only while a hue is
  set.  It is compiled with the first hue setting, which then takes about a
  second to show, and it adds 2 ms to a 1080p frame's 29 on an i.MX 8M Plus.

A Raspberry Pi's HEVC decoder (`v4l2slh265dec`) produces NV12 in 128-pixel
columns.  The EGL backends sample it in place when the driver lists the
SAND128 modifier for NV12: 1080p30 on a Pi 4 with no conversion.  On a Pi 5
six 1080p30 videos or one 2160p30 play at full speed, one 1080p video taking
9 % of a CPU core.  Otherwise `videoconvert` converts each frame on the CPU,
about half speed for 1080p on a Pi 4.  On the Vulkan backends the shader reads
the columns: 1080p30 plays at full speed on both, but the conversion takes much
of a Pi 4's GPU, and an app that draws every frame then does so at 30 to 50
fps.

Two limits are GStreamer's.  A V4L2 decoder does not notice HEVC that goes from
8 to 10 bits in mid-stream, and the picture stops until it goes back.  Full
range H.264 whose stream gives no other color information is drawn with too
much contrast when a V4L2 decoder plays it: `h264parse` drops the range up to
and including 1.28.10.

On a Raspberry Pi kernel older than September 2026 (6.18.33 for one), a decode
that stalls, as after a seek, can lock up that decoder until a reboot
(raspberrypi/linux#7609).

A Raspberry Pi 4 decodes H.264 in the firmware's own memory, 76 MB by default.
Several 1080p videos, or opening and closing them quickly, can run it out: the
decoder then hangs until a reboot, and every video fails with `Discovery
failed ...: timed out`.  Set `gpu_mem=256` in `config.txt` for such apps.

The Vulkan path needs:

* A Flutter engine of 3.50.0 or later.  Older engines have no Vulkan external
  textures (flutter/flutter#188855): they accept the texture and never draw
  it, so the video area stays empty with no error.
* An ivi-homescreen with `FlutterDesktopTextureBeginWork` (ihs_shared ABI
  1.24), which keeps the shell from destroying the device under an upload.
* An ivi-homescreen whose `ihs_pv_vulkan_context` answers without the
  compositor, or a build with `BUILD_COMPOSITOR=ON`.  Without it the plugin
  cannot reach the device and falls back to GL, which fails on a Vulkan
  backend (`player_init_failed`).
* A `video_player_linux` Dart side recent enough to wrap texture ids above
  the audio-only range in a `Texture`; the shell numbers VkImage textures
  from 2^48.

The shader reads the decoder's dma-buf in place when the device can import it
and its planes and strides are multiples of 16 bytes; any other frame is copied
to the GPU first.  The log says which (`Vulkan: reading the decoder's ...` or
`Vulkan: copying ...`), and `VIDEO_PLAYER_DMABUF=0` always copies.

On a small GPU the conversion takes much of its time.  An i.MX 8M Plus needs
about 26 ms for a 1080p frame read in place.  With drm-kms-vulkan it plays
1080p30 at full speed, with the app drawing at under 30 fps; in a window under
Weston, which draws with the same GPU, at about 0.9 of it.  Copying the frame
first is slower: about 0.7 of full speed on either.

The best workgroup size for the shader differs from GPU to GPU, so the player
picks it from a table of measured GPUs (`group_size.h`) and logs it
(`converted on the GPU in groups of ...`).  Others get 8x8.  On a Raspberry
Pi 4 (V3D 4.2) 16x16 takes 23 ms a 1080p frame against 36 ms for 8x8, which
lifts a software-decoded 1080p30 file from 0.8 to full speed.  On a Raspberry
Pi 5 (V3D 7.1) 16x16 takes 10 ms against 18 ms.  On the i.MX 8M Plus 8x8 is
best.  `VIDEO_PLAYER_VK_GROUP=16x16` (or any WxH) overrides the
table, for trying sizes on a new GPU or driver; a size the device does not
allow is ignored.

## GL upload

On the EGL backends the NV12 planes reach the GPU one of three ways, chosen
when the player starts and logged as `NV12 renderer: ...`:

* GLES 3, PBO upload: the default on GLES 3.0 and later.
* GLES 3, direct upload: the default on Vivante GPUs, whose driver serves a
  PBO upload far slower than a direct one (17 against 60 fps for 720p on an
  i.MX 8M Plus).
* GLES 2: on GLES 2.0-only GPUs, or when the GLSL ES 3.00 program does not
  build.

Each player draws with a GL context of its own that shares textures with the
shell's, so players and other plugins do not wait for one another.  Where the
shell gives no EGL context, cannot wait for a player's work at shutdown (before
ABI 1.24), or has no `EGL_KHR_surfaceless_context`, the player takes the shell's
texture context instead, one user at a time across the plugins.  The log says which
(`GL context: ...`).

Environment variables:

* `VIDEO_PLAYER_SHARED_CONTEXT=1` takes the shell's texture context anyway.
* `VIDEO_PLAYER_UPLOAD=pbo` or `direct` overrides the GLES 3 upload method.
* `VIDEO_PLAYER_FORCE_GLES2=1` takes the GLES 2 path on a GLES 3 GPU, to test
  it.
* `VIDEO_PLAYER_DMABUF=0` uploads each frame instead of drawing from the
  decoder's dma-buf.  `VIDEO_PLAYER_DMABUF_MODE=external` or `planes` allows
  only one way to import it: with the driver's conversion, or plane by plane
  with the player's shader.
* `VIDEO_PLAYER_DOUBLE_BUFFER=1` draws to a second texture and swaps, for a
  picture that flickers.  Any value turns it on; it needs GLES 3.
* `VIDEO_PLAYER_SCALE_METHOD` sets the `method` of GStreamer's `videoscale`, 0
  to 9 (default 1, bilinear), for frames that are scaled on the CPU.
* `VIDEO_PLAYER_HW_CONVERT=0` keeps `v4l2convert` out of the pipeline.  It is
  only used when the decoder cannot produce the frame format itself.
  Where its device takes one user at a time and is busy, the player goes on
  without it.

## Several videos at once

On the EGL backends every frame is converted to RGBA on the GPU, at the video's
full size however small it is shown.  Several large videos can take so much of
a small GPU that the app stops drawing smoothly.  For GPUs that were measured
the player has a limit, and while the playing videos go over it, it converts
the largest at 3/4, 2/3 or 1/2 of their size.  A video that is paused or ended
does not count, and the sizes go back up about three seconds after there is
room again.  The log says when a size changes (`converting 1920x1080 at ...`).

On an i.MX 8M Plus under Weston at 1280x720, with an app that draws every
frame:

| Playing at 30 fps              | Converted at            | App, no limit | App    |
| ------------------------------ | ----------------------- | ------------- | ------ |
| Six 1080p                      | 960x540                 | 22 fps        | 58 fps |
| One 1080p and five 720p        | 1280x720, all of them   | 40 fps        | 61 fps |

One or two 1080p videos at 30 fps keep their size there.

On a Raspberry Pi 5 at 1280x1440, with `drm-kms-egl` and the same app:

| Playing at 30 fps              | Converted at            | App, no limit | App    |
| ------------------------------ | ----------------------- | ------------- | ------ |
| Six 1080p                      | 1280x720                | 42 fps        | 60 fps |
| Four 1080p                     | 1440x810                | 56 fps        | 60 fps |
| One 2160p                      | 2880x1620               | 35 fps        | 48 fps |

Up to three 1080p videos at 30 fps keep their size there.  The limit helps the
app, not the decoder: H.264 is decoded on the CPU, and six 1080p videos still
drop frames.

On a Raspberry Pi 4 at 1280x1440, with `drm-kms-egl` and the same app:

| Playing at 30 fps              | Converted at            | App, no limit | App    |
| ------------------------------ | ----------------------- | ------------- | ------ |
| One 1080p                      | 1440x810                | 30 or 60 fps  | 60 fps |
| Two 1080p                      | 960x540                 | 16 fps        | 60 fps |
| Four 720p                      | 640x360                 | 39 fps        | 60 fps |

Up to two 720p videos at 30 fps keep their size there.

On an RK3566 (Radxa Zero 3) at 1280x720, off-screen, with the same app, after
the first 45 seconds of a three-minute run:

| Playing at 30 fps              | Converted at            | App, no limit | App    |
| ------------------------------ | ----------------------- | ------------- | ------ |
| Six 1080p                      | 1440x810                | 57 fps        | 59 fps |

Without the limit the app also dropped to 44 fps at times.  Up to four 1080p
videos at 30 fps keep their size there.

* The limits are in `convert_budget.h`.  GPUs other than these four always
  convert at full size.
* `VIDEO_PLAYER_CONVERT_RATE` sets the limit by hand, in megapixels a second:
  the pixels written, plus a quarter of the pixels read.  The i.MX 8M Plus has
  220, the Raspberry Pi 5 300, the RK3566 320, the Raspberry Pi 4
  75.  `0` turns it off.
* It needs ivi-homescreen 3.2.0 (ihs_shared ABI 1.27), which takes a texture
  that changes size.  On an older one videos stay at full size.
* The Vulkan backends always convert at full size.

## Network sources and buffering

Environment variables:

* `VIDEO_PLAYER_HTTP_TIMEOUT` is how many seconds an HTTP source may take to
  answer (default 30).  `0` waits for good.  The probe before it still gives up
  after 10 s.
* `VIDEO_PLAYER_USER_AGENT` and `VIDEO_PLAYER_PROXY` set the user agent and the
  proxy of an HTTP source.
* `VIDEO_PLAYER_RTSP_LATENCY` is how many milliseconds of an RTSP stream are
  buffered (default 200).  The stream comes over UDP.  Where no packet arrives
  within 1 s, as behind a firewall, it turns to TCP.
* `VIDEO_PLAYER_CONNECTION_SPEED` is the speed of the network in kbit/s
  (default 10000), from which an adaptive stream picks its quality.
* `VIDEO_PLAYER_BUFFER_SIZE` in bytes and `VIDEO_PLAYER_BUFFER_DURATION` in
  seconds set how much of a network stream is buffered.  Without them
  GStreamer decides.

## Decoder selection

playbin picks the decoder by rank.  When two have the same rank the choice
can be the slow one.  On an i.MX 8M Plus `vpudec` and `v4l2h264dec` both
rank primary + 1, and reading `v4l2h264dec`'s frames on the CPU runs below
20 fps for 720p, against 60 with `vpudec`.  Demote the one you do not want:

```
GST_PLUGIN_FEATURE_RANK=v4l2h264dec:NONE
```

## Audio output

The audio sink is the first that opens of `pipewiresink`, `pulsesink`,
`alsasink` and `autoaudiosink`, logged as `Selected audio sink: ...`. Each gets
one second, so a sound server that does not respond is passed over, as is one
with no output device. If none opens, the video plays without sound, and the
player looks again on each play and loop, and when an ALSA device is plugged in.

If a sound server's output goes away during playback, the video goes on without
sound after about two seconds. It also does if a sink fails, or turns out to play
to nothing (ALSA's null device). If that was not a sound server's sink, only
sound servers are then tried, until an ALSA device is plugged in. The equalizer
and the channel mix are kept for the next sink.

With `pulsesink`, the sink's clock paces playback, with any other sink the system
clock. ALSA may be set up to play to nothing, which takes samples as fast as they
come, and the clock of `pipewiresink` can jump when playback starts after a
pause.

`pipewiresink` does not correct for the difference between the system clock and
the output's. If the output's clock is slower, the sound falls behind over a long
video. Its `slave-method=resample` would correct it, but makes the pitch waver.

Environment variables:

* `VIDEO_PLAYER_AUDIO_SINK` names a sink element to try first.  `fakesink`
  plays without sound; it is made to wait for the clock, so position and speed
  read as they do with a device.
* `VIDEO_PLAYER_AUDIO_DEVICE` sets the sink's `device` (an ALSA PCM name for
  `alsasink`).
* `VIDEO_PLAYER_AUDIO_PROVIDE_CLOCK=0` paces playback by the system clock with
  any sink, and the sink slaves to it.  `1` lets any sink provide the clock.
* `VIDEO_PLAYER_AUDIO_CHANNELS` sets the output channel count, 1 to 8
  (default 2).  `audioconvert` mixes the stream up or down to it.
* `VIDEO_PLAYER_AUDIO_REORDER_MODE` sets `audioconvert`'s
  `input-channels-reorder-mode`: 0 never reorders (default), 1 reorders only
  unpositioned channels, 2 always reorders.
* `VIDEO_PLAYER_AUDIO_REORDER` sets the order such channels are taken to be
  in (`input-channels-reorder`): 0 GStreamer, 1 SMPTE (default), 2 CINE,
  3 AC3, 4 AAC.  Only read when `audioconvert` has these properties
  (GStreamer 1.26 and later).

This is also why ALSA's clock is not used unless asked for.  An ALSA
dmix advances its clock a period at a time, and with long periods video
synced to it comes out in bursts.  On an i.MX 8M Mini (MAX98357A, dmix at
48 kHz with its default 6000-frame / 125 ms periods), an 800x640 60 fps clip
with AAC sound, intervals between rendered frames outside 8-25 ms:

| Audio sink | Off the 60 fps beat | Longest gap |
|---|---|---|
| `alsasink` on the dmix, its own clock | 96% | 123 ms |
| `alsasink`, dmix with 1024-frame (21 ms) periods, its own clock | 45% | 36 ms |
| `alsasink`, system clock | 0% | 17 ms |
| no audio | 0% | 17 ms |

`pipewiresink` and `pulsesink` provide fine-grained clocks and do not need
this.  The trade-off: with the system clock in charge the sink slaves by
skew, so when the audio crystal drifts more than 40 ms against the system
clock it drops or repeats a chunk.  At tens of ppm that is a small skip
every ten minutes or so.

## Functional test case

https://github.com/toyota-connected/tcna-packages/tree/v3.0/packages/video_player/video_player_linux/example
