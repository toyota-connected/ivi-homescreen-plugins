# video_player_linux

This plugin is used with the pub.dev package `video_player`
https://pub.dev/packages/video_player

In conjunction with the linux specific plugin
https://github.com/meta-flutter/video_player_linux

## Runtime requirements

* gstreamer-1.0>=1.4
* glib-2.0
* gstreamer-video-1.0
* libavformat
* libavutil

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
* A Dart side (`video_player_linux` in tcna-packages) that wraps texture ids
  above the audio-only range in a `Texture`; the shell numbers VkImage
  textures from 2^48.

## Functional test case

https://github.com/meta-flutter/video_player_linux/tree/main/example
