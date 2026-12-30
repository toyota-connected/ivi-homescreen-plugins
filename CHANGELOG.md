# Changelog

## v3.1.0

`camera_pipewire` now does most of what an app expects of a camera, on the EGL
and the Vulkan backends. `video_player_linux` plays HEVC on a Raspberry Pi 5
without the CPU, and keeps the app smooth when large videos play. Update if an
app shows a camera, plays large or several videos, or uses a camera and a video
player together.

### Upgrading

- `camera_linux` and `camera_pipewire` go together: use the `camera_linux` of
  tcna-packages v3.1.0. With an older `camera_pipewire` its image stream stays
  empty, and nothing is logged. An older `camera_linux` works with this
  `camera_pipewire`, without the new features (#392)
- `camera_pipewire` follows the resolution preset. An app that asks for `high`
  or more got 640x480 and now gets the real size, with the load that goes with
  it (#384)
- `initialize` of `camera_pipewire` replies when the first picture is up, or
  with an error after 10 seconds. It replied before the camera had started
  (#383)
- with a shell built with `BUILD_COMPOSITOR=OFF`, the image stream and the
  errors of `initialize` need ivi-homescreen v3.2.2. An older one lacks the
  calls they use, and listening to the images fails with `not_supported` (#383,
  #385)
- cameras of `camera_pipewire` are listed by name, such as `MX Brio (V4L2)`,
  where they had their PipeWire node number. `create` still takes the number
  (#400)
- recording is not implemented in either camera plugin, and `camera` cannot
  take a picture. These calls reported success, or never replied; they now fail
  with `not_implemented` (#381)
- on the EGL backends, large videos are drawn smaller when the GPU is short, on
  an i.MX 8M Plus, a Raspberry Pi 4 and 5 and an RK3566. On a Raspberry Pi 4
  one 1080p video is converted at 1440x810. `VIDEO_PLAYER_CONVERT_RATE=0` turns
  this off. It needs ivi-homescreen v3.2.0 (#367, #370, #371, #377)

### camera_pipewire

- a preview on the Vulkan backends, where a camera showed nothing. It needs a
  Flutter engine of 3.50 or later (#405, #406, #407)
- the preview is converted on the GPU, and read from the camera's buffers
  without a copy where the driver can import them. `CAMERA_DMABUF=0` copies
  (#386, #388, #403)
- NV12 cameras (#402)
- zoom, exposure and focus lock, and exposure offset, for cameras that have the
  controls (#404, #409)
- the lens direction and sensor orientation, where libcamera knows them (#401)
- each camera has an image stream of its own, so two can stream at once. The
  images of all open cameras were mixed (#391, #392)
- the image stream works with MJPEG cameras (#397)
- a camera can be created twice, each with its own preview (#390)
- a camera that fails or is unplugged is reported to the app (#383)
- cameras are found when PipeWire starts after the shell (#382)
- no crash at start without a PipeWire server (#381)
- a hot restart lets go of the cameras from before it (#396)
- image frames are sent on the platform thread (#385)
- pictures are read back from the preview, which saves a copy of every frame
  (#394)

### video_player_linux

- on a Raspberry Pi 5, HEVC goes straight from the decoder to the GPU. One
  1080p video takes 9 % of a core instead of 108 %, and six play at full speed
  (#372)
- the same on the Vulkan backends of a Raspberry Pi 4 and 5. Video plays at full
  speed and takes less CPU, but the GPU does more: an app that draws every frame
  can drop below 60 fps, on a Raspberry Pi 4 with one video already (#373)
- a stream that changes size plays on. It ended with an error on a Raspberry
  Pi 4 and went on at 2 fps on an i.MX 8M Plus (#375, #376)
- the sound no longer stays late after the player is held up (#379)
- the shell no longer hangs when it quits while a video is being opened (#368)
- the log says why discovery failed when it timed out. The README covers the
  Raspberry Pi 4 firmware memory that several videos need (#387), and the
  environment variables for network sources, buffering and dma-buf import

### Both

- each player and each camera draws with a GL context of its own. Used
  together, one could make the other's drawing fail, and a Debug shell aborted
  (#393, #398, #399)
- the plugins share their GL context and Vulkan helpers in `plugins/common`
  (#399, #408)

### Build and CI

- CI runs the unit tests of `camera_pipewire` and `plugins/common` (#389, #399)
- a new meson rebuilds libcamera instead of restoring the old build (#366)
- meson is updated (#365)

## v3.0.8

Fixes for `video_player_linux` and both camera plugins. Update if an app plays
HEVC on a Raspberry Pi, plays a network stream, changes a video's picture
settings, shows a camera preview with PipeWire 1.6, or creates and disposes
players or cameras more than once.

`video_player_linux`:

- HEVC plays on a Raspberry Pi 4. No HEVC file did; the stream ended with
  "not-negotiated". On the EGL backends the decoder's frames are imported as
  they are. The Vulkan backends convert them on the CPU, about half speed for
  1080p (#342)
- `create` no longer holds the platform thread while the media is probed. A
  source that does not answer, such as an RTSP camera that is switched off,
  froze the app for the 10 s the probe waits (#349)
- `pause`, a picture setting changed while paused, and an audio setting no
  longer wait on the platform thread for a source that has stalled (#362)
- brightness, contrast, saturation and hue are applied on the GPU, in the
  conversion that already runs. Setting one used to restart the pipeline and
  move every frame to the CPU from then on (#343)
- with a Vulkan backend, the picture no longer freezes for most of a second
  when a hue is first set (#357)
- with a Vulkan backend on a Raspberry Pi 5, a 1080p frame converts in 10 ms
  instead of 18 (#345)
- the rows and columns a decoder pads with are left out of the picture. On an
  i.MX 8M Plus a 640x360 video was drawn as 640x368, with the extra rows at
  the bottom (#354)
- a live stream no longer logs "Failed to set playback speed" and "Seek
  Failed" when it starts; a source that cannot seek is not asked to (#353)
- the player uses the texture id the host returns. With a host that never
  hands an id out twice (ivi-homescreen after v3.2.1), a player created after
  another was disposed no longer gets that player's id and its events. With
  an older host nothing changes (#355)
- `VIDEO_PLAYER_VK_GROUP` takes two plain numbers only. A number past 32 bits
  wrapped and was accepted (#347)

`camera` and `camera_pipewire`:

- `camera_pipewire` shows a preview on PipeWire 1.6. The stream failed right
  after its format was settled, and nothing was logged. Older servers were not
  affected (#358)
- both plugins give the preview texture back on dispose. `camera` (libcamera)
  kept the device and a texture for every create; `camera_pipewire` kept a
  set for every camera id it had seen (#361)
- both plugins use the texture id the host returns, as the video player now
  does (#356)

Build:

- with `BUILD_UNIT_TESTS=ON`, `ctest` lists the plugin tests. They were built
  and silently left out (#346)
- CI caches its apt packages and limits how long a job may run (#348)

## v3.0.7

Fixes for `audioplayers_linux`, `video_player_linux` and the shared GLib
loop. Update if an app plays sound with audioplayers 6.8, or if a shell
logs GLib criticals or hangs on exit.

- `audioplayers_linux` answers `setAudioContext` on a player, as upstream
  audioplayers_linux 4.3.0 does. audioplayers 6.8 sends it before each sound;
  without it a flame_audio game played nothing. `init` now disposes the
  players, and `emitError` keeps its message (#340)
- the shared GLib loop no longer logs two GLib criticals at every exit, and no
  longer hangs on exit when the shell shuts down before the loop's thread has
  started. This affects any shell built with `video_player_linux`,
  `audioplayers_linux` or `secure_storage` (#337)
- `video_player_linux`: a silent run with `VIDEO_PLAYER_AUDIO_SINK=fakesink`
  plays in real time, so the position and speed read from it are right.
  Playback on a real device was not affected (#338)

## v3.0.6

One fix for `video_player_linux`, and a correction to its docs. Update if an
app plays video on a Vulkan backend on a Raspberry Pi 4.

- with a Vulkan backend, the GPU conversion uses the work size that suits the
  GPU. On a Raspberry Pi 4 a 1080p frame takes 23 ms instead of 36, and 1080p30
  H.264 plays at full speed with DRM Vulkan instead of about 0.8x. Other GPUs
  are unchanged. `VIDEO_PLAYER_VK_GROUP` overrides the choice, for trying sizes
  on another GPU (#335)
- the README and the v3.0.5 notes gave the 1080p speed under Wayland on an
  i.MX 8M Plus wrong; it is about 0.9x (#334)

## v3.0.5

Three fixes for `video_player_linux`. Update if an app plays video on a Vulkan
backend, lets people seek while a video plays, or changes its picture settings
while it is paused.

- with a Vulkan backend, the GPU converts the frames, not the CPU. On an
  i.MX 8M Plus, 1080p30 plays at full speed with DRM Vulkan and at about 0.9x
  under Wayland. It played at less than a tenth of full speed before. The
  colors now match the EGL backends; they were slightly too dark (#332)
- a seek during playback goes to the exact position. It went to the key frame
  before it, which can be many seconds early (#331)
- dragging a progress bar shows more pictures along the way (#331)
- brightness, contrast, saturation and hue changed while a video is paused show
  at once. After the first change, they showed only once it played again (#330)

A seek can take longer than before when key frames are far apart: 0.7 to 1.6
seconds on an i.MX 8M Plus with 1080p and a key frame every ten seconds. With a
Vulkan backend the first frame takes about 0.6 seconds longer there, while the
driver compiles a shader.

## v3.0.4

Two fixes for `video_player_linux`. Update if an app plays more than one video
at a time.

- a second video plays when the hardware color converter (`v4l2convert`) is
  already in use. It did not play at all (#327)
- with PipeWire, videos started together all keep their sound. A later one could
  play without it, and starting took about three seconds longer (#328)

## v3.0.3

One fix for `video_player_linux`. Update if you use v3.0.2 with PipeWire.

- with PipeWire, the pitch no longer wavers. v3.0.2 had PipeWire resample the
  sound to keep up with the system clock, and its correction overshoots (#325)

Sound can again fall behind over a long video if the output's clock is slower
than the system's. On a USB sound card it stayed within about 22 ms for 20
minutes.

## v3.0.2

Fixes for `video_player_linux`. Nothing else changes. Update if you use v3.0.1:
it can hang with PipeWire, and when an app sets a channel mix.

### Sound

- with PipeWire, a seek before the first `play()`, or closing a player that
  never played, no longer hangs (#316)
- videos play without sound when the sound server is running but has no output.
  They did not play at all (#316)
- with PipeWire, the system clock paces playback. With 1.6, a paused video
  skipped ahead by the length of the pause if another program kept the output
  running. With 1.4, a video started after the output was idle could race to its
  end or stall (#317, #323)
- with PipeWire 1.4 and newer, sound keeps up with the picture when the output's
  clock is slower than the system's (#323). This can make the pitch waver, and
  v3.0.3 takes it out again
- `VIDEO_PLAYER_AUDIO_PROVIDE_CLOCK=0` works with PipeWire (#323)
- setting a channel mix no longer hangs the app, which v3.0.1 did, and custom
  mix values are applied (#320)
- the equalizer, channel mix and position are kept when the sound goes away and
  comes back, and changing the equalizer or the channel count no longer restarts
  the video (#320)
- if the next audio sink fails after the sound went away, the video goes on
  without sound. It froze before (#320)
- when the sound server's output goes away during playback, the video goes on
  without sound after about two seconds (#317)
- when ALSA plays to nothing, a video no longer freezes after a pause. The
  player goes on without sound, and tries only sound servers until an ALSA
  device is plugged in (#319)

### Colors

- grayscale video that does not name its color matrix, as from FFV1 and AV1, is
  gray. It was teal or red (#318)
- full-range video that does not name its color matrix keeps its darkest and
  brightest shades (#318)
- picture settings (brightness, contrast, hue, saturation) have an effect, and
  no longer restart the video (#320)

## v3.0.1

Fixes for `video_player_linux`. Nothing else changes.

### Loading and playback

- `initialize()` finishes before `play()`, with the first frame on screen. An
  app that waited for it, as the `video_player` docs show, waited forever
  (#311)
- each player now holds its decoder and audio output from creation, not from
  the first `play()` (#311)
- seeking while paused shows the exact frame, and a finished video stays on its
  last one (#311)
- over a slow link, playback waits for the buffer to fill before it starts
  (#311)

### Sound

- videos load when the PipeWire or PulseAudio plugin is installed and no server
  is running. One that does not respond is given up on after a second (#312)
- a player that starts without sound looks for a sink again on each play and
  loop (#312)
- the system clock paces playback with every sink but `pipewiresink` and
  `pulsesink`, so that a video does not race when ALSA plays to nothing. On a
  real ALSA device this can drop or repeat a short piece of sound now and then;
  `VIDEO_PLAYER_AUDIO_PROVIDE_CLOCK=1` goes back to the sink's clock (#312)

### Colors

- on EGL, video uses its own color matrix and full brightness; it was dull, and
  HD colors were off (#313)
- on Vulkan, video that does not state its color range is taken as limited, as
  nearly all of it is. Full-range H.264 that loses its range before the
  conversion now looks slightly off (#313)
- the first frame is no longer cyan at times with two players on EGL (#313)

## v3.0.0

The first tagged release, from the `v3.0` branch, for ivi-homescreen v3.x. It
covers the changes made in 2026.

### Upgrading

- use ivi-homescreen v3.2.0 or newer. `video_player_linux` does not build with
  an older one (#281)
- the Firebase plugins are gone (#268); `firebase_ffi` does the job without
  one. So are flatpak, replaced by
  [flatpak_dart](https://github.com/flatpak-minimal/flatpak_dart) (#298), and
  `filament_view` (#212)
- `url_launcher` refuses `file:` URLs unless it is built with
  `-DURL_LAUNCHER_ALLOW_FILE=ON` (#280)
- `secure_storage` keeps each app's items apart. Items from older versions move
  over when they are first read (#293)
- plugins log through `ihs_shared`, not spdlog, so `IHS_LOG_LEVEL` sets the
  level (#257)

### video_player_linux

- plays on the Vulkan backends, through VkImage textures (#281, #285)
- samples a decoder's dma-bufs in place on EGL, whole or per plane, NV12 or
  I420, with no CPU copy (#284, #286, #287, #288)
- converts in hardware with `v4l2convert` when that helps (#274), runs on GLES
  2.0 GPUs (#282), and plays 60 fps on an i.MX 8M Plus (#283)
- picks decoders through playbin (#245), picks an audio sink that works, and
  moves to a real one when a sound device appears (#246, #248)
- looping and buffered ranges (#244), playback rate, equalizer, balance and
  audio-only mode (#249)
- `VIDEO_PLAYER_AUDIO_PROVIDE_CLOCK=0` keeps video smooth where the audio clock
  moves in large steps, as with ALSA dmix (#303)
- a disposed player releases its whole pipeline, and no longer races or
  deadlocks with events (#304, #307)
- draws nothing when there is no GL context (#279), and handles padded NV12
  frames (#247)

### Other plugins

- `gamepads_linux` is new: game controllers through SDL3, for the `gamepads`
  package (#265)
- `comp_region` works again: it had no build option and was never registered
  (#309)
- `audioplayers_linux` is rewritten, with working loop mode and error reports,
  and checks TLS certificates (#252)
- `secure_storage` does not log secrets (#272), reports keyring errors (#242),
  and keeps keyring calls off the platform thread (#293)
- `url_launcher` checks the scheme before launching (#273), and does not block
  on `xdg-open` for more than 2 s (#277)
- the camera plugins never overwrite a file or follow a planted link when they
  save, and survive a corrupt JPEG frame (#297)
- `layer_playground_view` renders on the Vulkan backends and can be scanned out
  directly (#259, #260, #261, #262, #263, #264)
- `layer_playground_view` and `nav_render_view` use the current compositor
  interface (#253, #266)
- `curl_client` reuses connections, can ask for HTTP/3, and reports the HTTP
  version (#301)
- calls with missing arguments no longer crash the shell (#241), and the GLib
  main loop no longer hangs the exit (#255)

### Build, CI and docs

- builds with libc++ 23, and does not wrap system headers in `extern "C"`
  (#258, #269, #270, #271)
- CI is rebuilt and can build against a chosen shell branch (#213, #239), runs
  on Ubuntu 24.04 (#275), and pins its actions and Python tools (#295)
- a security policy (#302), and what an app needs on the Dart side of
  `video_player_linux` (#294)

### Contributors

AhmedAdelWafdy7, Akihiko Komada, Andrew Wells, Jamie Kerber, Joel Winarske,
Pascal Linder, Stefan de Kraker, tanmayhutt
