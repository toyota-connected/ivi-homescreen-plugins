# Changelog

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
