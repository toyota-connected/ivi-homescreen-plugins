# Camera Plugin

The cameras that [libcamera](https://libcamera.org) lists, for the pub.dev package [camera](https://pub.dev/packages/camera), without PipeWire.  The Dart side is `camera_linux`, the same as for `camera_pipewire`: both answer the same calls, so an image has one plugin or the other.  What they share is in `plugins/common/camera`.

It needs libcamera 0.4 or later.

## What it does

- **Preview** on the OpenGL and Vulkan backends, drawn from the camera's dma-bufs where the GPU takes them.  It takes YUYV, NV12 and MJPEG, in the size nearest to the resolution preset.
- **Rates** of a USB camera are read from its V4L2 device, as libcamera does not tell them: a camera whose uncompressed pictures are slow in a size gives MJPEG.
- **Controls**: zoom, locking the exposure and focus, and offsetting the exposure from -2 to 2 EV in thirds, each where the camera has it.  A USB camera's are set on its V4L2 device, as libcamera has no zoom or focus for those; it takes an offset only with its exposure locked.  Other cameras' go through libcamera.
- **Pictures** are saved as JPEG in the user's pictures folder (`XDG_PICTURES_DIR`), in the preview's size, which the resolution preset sets (`max` gives the largest), once the exposure has settled, and turned upright for the device's orientation or the locked one.
- **Image streams**, as I420, or as NV21 or BGRA if `imageFormatGroup` asks for it, and **videos**.  Videos need GStreamer when the plugin is built, and ALSA for their sound.  The sound is from ALSA's `default` device, which is PulseAudio or PipeWire on a system that has them; `CAMERA_SOUND_SOURCE` names another, such as `plughw:CARD=Brio`.  Without a device that works, a video has no sound.  The file is a fragmented MP4, so that a full disk costs at most the last second: the app gets a camera error at once, and `stopVideoRecording` gives the video up to there.
- **The flash** is the first LED in `/sys/class/leds` named `*:flash`, given to back cameras only.  Set `CAMERA_FLASH_LED` to another LED's name, or to `none`.  `auto` lights it when the picture is dark and, where libcamera gives the sensor's gain, that is well above its lowest.  It needs write access to the LED's `brightness`.
- **The device's orientation** comes from iio-sensor-proxy's accelerometer, and is sent to the app as it changes.

`CAMERA_OUTPUT_FORMAT` (`YUY2`, `NV12` or `MJPEG`) asks for one format only.

## What it does not do yet

- Exposure and focus points.
- One camera twice: libcamera lets one user at a time have it, so a second `initialize` fails with "it is in use".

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