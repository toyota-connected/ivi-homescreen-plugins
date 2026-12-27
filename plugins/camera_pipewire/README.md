# Camera Plugin (PipeWire) [WIP]

This plugin is used with the pub.dev package `camera`
https://pub.dev/packages/camera

It takes its pictures from PipeWire.  The `camera` plugin beside it uses
libcamera instead; build one of the two.

## What it does

- Lists the cameras PipeWire has.
- Shows a live preview, at 640x480 and 30 frames a second.
- Pauses and resumes the preview.
- Saves a picture from the preview as a JPEG file in the user's pictures
  directory.

Recording a video is not implemented.  `startVideoRecording` and
`stopVideoRecording` fail with the error `not_implemented`.

## Build

It is off by default.  Turn it on with `-DBUILD_PLUGIN_CAMERA_PIPEWIRE=ON`.  It
needs the development files of `libpipewire-0.3`, `glib-2.0` and `libjpeg`.

## Environment variables

- `CAMERA_OUTPUT_FORMAT` is what to ask the camera for: `YUY2` (default) or
  `MJPEG`.  The camera has to offer it at 640x480.  Without the variable the log
  has an error about an unsupported value, which is harmless.

## Functional Test Case

https://github.com/toyota-connected/tcna-packages/tree/v3.0/packages/camera/camera_linux/example

## No camera is found

PipeWire and a session manager such as WirePlumber have to be running, and to
have found the camera.  It is listed under Video, Sources, by:

```
wpctl status
```

If the camera is missing there, the user may not be allowed to open it.  Add the
user to the `video` group:

```
sudo usermod -a -G video $LOGNAME
```

Reboot after.  Logging out and in again does not always work.
