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
      ref: v2.0
      path: packages/video_player/video_player_linux
```

## Runtime requirements

* gstreamer-1.0>=1.4, with gstreamer-video, -audio, -tag and -pbutils
* glib-2.0
* libudev
* EGL and GLESv2 (GLES 2.0 is enough; GLES 3.0 is used when present)

## Rendering paths

The plugin follows the shell's backend; there is nothing to configure.

* EGL backends (wayland-egl, drm-kms-egl, headless-egl): each frame is
  converted from NV12 to RGBA by a GL shader into a GL texture.  Works with
  any Flutter engine.
* Vulkan backends (wayland-vulkan, drm-kms-vulkan): each frame arrives from
  GStreamer as RGBA and is uploaded into a VkImage on the shell's device,
  handed to the engine as a `kFlutterDesktopGpuSurfaceTypeVkImage` texture.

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

## GL upload

On the EGL backends the NV12 planes reach the GPU one of three ways, chosen
when the player starts and logged as `NV12 renderer: ...`:

* GLES 3, PBO upload: the default on GLES 3.0 and later.
* GLES 3, direct upload: the default on Vivante GPUs, whose driver serves a
  PBO upload far slower than a direct one (17 against 60 fps for 720p on an
  i.MX 8M Plus).
* GLES 2: on GLES 2.0-only GPUs, or when the GLSL ES 3.00 program does not
  build.

Environment variables:

* `VIDEO_PLAYER_UPLOAD=pbo` or `direct` overrides the GLES 3 upload method.
* `VIDEO_PLAYER_FORCE_GLES2=1` takes the GLES 2 path on a GLES 3 GPU, to test
  it.
* `VIDEO_PLAYER_HW_CONVERT=0` keeps `v4l2convert` out of the pipeline.  It is
  only used when the decoder cannot produce the frame format itself.

## Decoder selection

playbin picks the decoder by rank.  When two have the same rank the choice
can be the slow one.  On an i.MX 8M Plus `vpudec` and `v4l2h264dec` both
rank primary + 1, and reading `v4l2h264dec`'s frames on the CPU runs below
20 fps for 720p, against 60 with `vpudec`.  Demote the one you do not want:

```
GST_PLUGIN_FEATURE_RANK=v4l2h264dec:NONE
```

## Functional test case

https://github.com/toyota-connected/tcna-packages/tree/v2.0/packages/video_player/video_player_linux/example
