# Camera Plugin [WIP]

This plugin is used with the pub.dev package `camera`
https://pub.dev/packages/camera

This file contains the development plan for the Camera Plugin project.

## Current Progress

The Camera Plugin handles `availableCameras`, `create`, `initialize`, `takePicture`, `setFlashMode`, and `lockCaptureOrientation` / `unlockCaptureOrientation`.  It needs libcamera 0.4 or later.

- A picture is one still from the camera, NV12 or (from a USB camera) YUYV, saved as a JPEG in the user's pictures folder (`XDG_PICTURES_DIR`).  It is taken once the exposure has settled, after 10 to 120 frames (judged from the frames where libcamera does not report it), and turned upright for the device's orientation, or the locked one.
- The flash is the first LED in `/sys/class/leds` named `*:flash`, given to back cameras only.  Set `CAMERA_FLASH_LED` to another LED's name, or to `none`.  `torch` lights it, `always` lights it for the picture, and `auto` takes the picture again with it lit when the first is dark and, where libcamera gives the sensor's gain, that is well above its lowest.  It needs write access to the LED's `brightness`.
- The device's orientation comes from iio-sensor-proxy's accelerometer, claimed at the first `create`, and is sent to the app as it changes.  Without iio-sensor-proxy it stays portrait up.
- The `max` preset takes the camera's largest still size.  Disposing a camera ends a picture being taken.

Recording a video is not implemented: those calls fail with the error `not_implemented`.  There is no preview either: the camera's texture stays blank.

## Future Development

The following aspects are still under development:

- Session and FrameSink classes: These classes need to be created to handle different parts of the camera's operation.

## Build libcamera

### Clang

    git clone https://git.libcamera.org/libcamera/libcamera.git
    cd libcamera
    CC=/usr/bin/clang CXX=/usr/bin/clang++ CXX_FLAGS=-stdlib=libc++ LDFLAGS=-stdlib=libc++ meson build -D lc-compliance=false
    ninja -C build install -j `nproc`

### GCC

    git clone https://git.libcamera.org/libcamera/libcamera.git
    cd libcamera
    meson build
    ninja -C build install -j `nproc`

## libcamera logging output

To minimize libcamera logs to only errors use

    export LIBCAMERA_LOG_LEVELS=*:ERROR

## Functional Test Case

https://github.com/flutter/packages/tree/main/packages/camera/camera/example

## Error enumerating cameras

If you see errors in homescreen log similar to:

```
/dev/media0[]: Failed to open media device at /dev/media0: Permission denied
```

Likely the user needs to be added to the `video` group:

```
sudo usermod -a -G video $LOGNAME
```

Reboot after. Logout/login will not always work.