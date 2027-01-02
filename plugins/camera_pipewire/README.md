# Camera Plugin (PipeWire) [WIP]

This plugin is used with the pub.dev package `camera`
https://pub.dev/packages/camera

It takes its pictures from PipeWire.  The `camera` plugin beside it uses
libcamera instead; build one of the two.

The app must also depend on the Dart side, `camera_linux` in tcna-packages:

```yaml
dependencies:
  camera: ^0.11.3+1
  camera_linux:
    git:
      url: https://github.com/toyota-connected/tcna-packages.git
      ref: v3.0
      path: packages/camera/camera_linux
```

The two go together.  `camera_linux` 0.2.0 needs this plugin from v3.1.0 for
its image stream; with an older one the stream stays empty, and nothing is
logged.  An older `camera_linux` works with this plugin, but has no zoom,
exposure or focus control, takes every camera as a front one, and streams
images from one camera at a time.

## What it does

- Lists the cameras PipeWire has, each by its description, such as
  `MX Brio (V4L2)`.  Cameras that share one are numbered by the USB port they
  are in, as `C270 HD WEBCAM (V4L2) (2)`, so each keeps its name when it is
  plugged in again in the same port.  A camera whose firmware gives no name
  is shown by its USB product number, as `0825 (V4L2)`.  `create` also takes
  a PipeWire node number, as camera names were before.
- Says which way each camera faces: front or back where libcamera knows it
  from the firmware, with its rotation, made clockwise, as the sensor orientation, and
  external for every other camera, USB ones among them.  `camera_linux` reads
  it with `getCameraDescriptions`, and from older plugins takes every camera
  as a front one.
- Shows a live preview, in the size and at the rate the app asks for, or the
  nearest the camera offers.
- Pauses and resumes the preview.
- Zooms a camera with V4L2's `zoom_absolute`, which PipeWire passes on.  The
  levels are its values over its least, so the MX Brio's 100 to 400 is 1.0 to
  4.0; a camera without it has 1.0 only, and other levels fail with
  `ZOOM_ERROR`.
- Locks and frees a camera's exposure with V4L2's `auto_exposure`, and its
  focus with `focus_automatic_continuous`.  `initialize()` sets both to auto,
  as it tells the app.  A camera without autofocus takes either focus mode and
  changes nothing.
- Offsets a locked exposure from -2 to 2 EV in thirds, by scaling the
  `exposure_time_absolute` it was locked at: +1 doubles it.  With the exposure
  on auto only 0 is taken, and other offsets fail with
  `EXPOSURE_OFFSET_ERROR`; a camera without these controls has 0 only.
- Saves a picture from the preview as a JPEG file in the user's pictures
  directory, turned upright: by the camera's rotation, and for the orientation
  the app locked, or else the way the device is held, from iio-sensor-proxy's
  accelerometer.  An external camera's pictures are turned only by a lock.
  On a device whose cameras are not mounted sideways, `landscapeRight` is no
  turn, as `camera_linux` always reports it.
- Lets a picture wait, 4 seconds at most, until the exposure has settled after
  the camera was opened.
- Lights a flash LED for back cameras: `torch` until it is turned off, `always`
  for each picture, once the exposure has settled with it, and `auto` when
  the preview is dark.  PipeWire does not give the sensor's gain, so dark is
  a mean brightness under 35 of 255.  It is the first LED in
  `/sys/class/leds` named `*:flash`, and its `brightness` must be writable.
  Other cameras fail with `FLASH_ERROR`.
- Records videos as MP4 files with H.264, and AAC for the sound, in the user's
  videos directory.  They can be paused, and go on while images are streamed.
  See [Video](#video).
- Streams images to the app, each camera on a channel of its own, so several
  can stream at once.
- Shows one camera more than once.  Each `create` has a preview of its own, but
  they share what the camera captures, so all have to ask for the same size;
  another size fails with `initialize_failed`.
- Lets go of the cameras from before a hot restart.

`initialize` replies once the first picture is up, or with an error if the
camera does not start or gives no picture in 10 seconds.  When a camera is
unplugged or PipeWire stops, the app gets `error` and then `camera_closing`,
and the preview does not go over to another camera.  Dispose of the camera
then, and ask for the cameras again.  `CameraController` passes the error on
since version 0.11.3+1 of the package `camera`.

| `ResolutionPreset` | Size asked for |
| --- | --- |
| `low` | 320x240 |
| `medium` | 640x480 |
| `high` | 1280x720 |
| `veryHigh` | 1920x1080 |
| `ultraHigh` | 3840x2160 |
| `max`, or none | the largest there is |

A camera without that size gives the largest that fits in it, or else its
smallest.  The size counts before the rate: a camera that has 1920x1080 at only 5
frames a second gives that.  `fps` is 30 if the app does not say.

The preset sets the size of saved pictures as well, as Flutter has it: they have
the size of the preview.  An app that wants the largest pictures asks for `max`.
A larger picture than the preview is not offered: a USB camera gives one size at
a time, so the preview would stop for each, for about 3 seconds with an MX Brio.

The camera's pictures are taken in YUY2, NV12 or MJPEG; at the same size and
rate in that order, as MJPEG costs a decode.  YUY2 and NV12 can be drawn from
the camera's dma-bufs where the GPU takes their rows' length; otherwise they are
copied, as MJPEG is.  The image stream gives I420 in BT.601 video range, from
YUY2 or NV12 as the camera sends it, or from MJPEG through RGB.

An app that asks for `nv21` or `bgra8888` as its `imageFormatGroup` gets its
images so, in one plane without padding, if its `camera_linux` is later than
0.2.0.  They are made from the I420.  All others, `jpeg` too, get I420.

Exposure and focus points are not implemented.

The preview is not turned here but in `camera_linux`, which is told how the
device is held: from iio-sensor-proxy's accelerometer, once a built-in camera
is listed or opened.  A device whose cameras are not mounted sideways is taken
as made for landscape, and is at `landscapeRight` when held that way.

## Network cameras

The plugin opens no RTSP address itself.  GStreamer can give such a camera to
PipeWire, where the plugin finds it by its `node.description`.  For one that
sends H.264:

```
gst-launch-1.0 rtspsrc location="$URL" latency=100 ! rtph264depay \
  ! avdec_h264 ! videoconvert ! videorate \
  ! video/x-raw,format=NV12,framerate=30/1 \
  ! identity drop-allocation=true \
  ! queue leaky=downstream max-size-buffers=2 max-size-bytes=0 max-size-time=0 \
  ! pipewiresink mode=provide sync=false \
    stream-properties='props,media.class=Video/Source,media.role=Camera,node.description=Garage'
```

`pipewiresink` stops the pipeline while no app shows the camera, and `rtspsrc`
then keeps all that it receives: the next app would get it at once, as a burst
of old pictures.  The `queue` drops them instead, and `identity` is there
because the pipeline would otherwise wait for the sink in spite of the queue.
This way the stream is decoded all the time.

The pipeline ends when the camera's stream does.  The app then gets an error as
for an unplugged camera, and something has to start the pipeline again.

If the network goes silent instead, the pictures stop and the app is not told
at first.  They come back by themselves after a short break; 10 seconds were
tested.  Otherwise `rtspsrc` gives up after about 30 seconds, and the pipeline
ends as above.

## Video

PipeWire gives the picture and the sound, and GStreamer encodes them and writes
the file.

- Any PipeWire `Video/Source` node that is listed can be recorded, not only
  cameras.
- The sound comes from PipeWire's default source, if the app asks for sound
  with `enableAudio`.  `CAMERA_SOUND_SOURCE` names another node; an
  `Audio/Sink` gives what it plays.  If no sound comes in 1.5 seconds, the
  video is recorded without, which is logged.
- The H.264 encoder is the first of these that works for the size:
  `v4l2h264enc`, `vah264enc`, `vah264lpenc`, `x264enc`, `openh264enc`.  For AAC
  it is `fdkaacenc`, `avenc_aac`, `voaacenc` or `faac`.  `mp4mux`, `h264parse`
  and `videoconvert` are needed too.
- `videoBitrate` is a tenth of a bit for each pixel if the app does not say, so
  6 Mbit/s for 1920x1080 at 30 frames a second.  `audioBitrate` is 128 kbit/s.
- The file says how players are to turn it, for the orientation locked or held
  when the recording started.
- Pictures that the encoder has no time for are left out.
- Disposing of a camera that is recording ends the recording and keeps the
  file.
- The file is a fragmented MP4, written in pieces of a second.  If the disk fills
  up, the app gets a camera error at once, and `stopVideoRecording` gives the
  video up to the last whole piece.  The camera goes on.  If the app is killed,
  the file stays playable, but some players show it as a second long, and it
  doesn't say how to turn it.

Without GStreamer, or without an encoder, `startVideoRecording` fails with
`not_implemented` or `recording_failed`.

## Build

It is off by default.  Turn it on with `-DBUILD_PLUGIN_CAMERA_PIPEWIRE=ON`.  It
needs the development files of `libpipewire-0.3`, `glib-2.0`, `gio-2.0` and
`libjpeg`.  Recording videos also needs those of GStreamer 1.20 or later and its
base plugins; it is left out without them.

Each camera draws its preview with a GL context of its own that shares textures
with the shell's, so cameras and other plugins do not wait for one another.
Where the shell gives no EGL context, cannot wait for the plugin's work at
shutdown (before ABI 1.24), or has no `EGL_KHR_surfaceless_context`, the camera
takes the shell's texture context instead, one user at a time across the plugins.  The log says
which (`GL context: ...`).

On the Vulkan backends there is no GL: the preview is a ring of `VkImage`s on
the shell's Vulkan device, each picture converted there by a compute shader
(`plugins/common/camera/shaders/camera_to_rgba.comp`, built into the `.inc` files beside it).  YUY2
and NV12 are read by the shader from the camera's dma-bufs where the device
imports them (`dma-buf import on` in the log); otherwise, and for MJPEG, each
picture is copied to the GPU.  A picture is converted on the CPU there: from
the frame last shown, or, when the frames are not copied, from the next one,
which takePicture waits for.  Each invocation converts 8 pixels of a row, in
groups of 16x16 where the device allows that many, else 8x8.  The log says
`Vulkan textures: ...`, with the group size, and `the engine took its first
image` once it draws one; an engine from before Flutter 3.50 takes the texture
and never does.

## Environment variables

- `CAMERA_OUTPUT_FORMAT` takes only `YUY2`, only `NV12` or only `MJPEG` from
  the camera.  Without it the plugin takes the one that suits the size and
  rate, in that order if more than one does.
- `CAMERA_FLASH_LED` names another LED for the flash, or `none`.
- `CAMERA_SHARED_CONTEXT=1` takes the shell's texture context anyway.
- `CAMERA_DMABUF=0` copies each picture instead of drawing from the camera's
  dma-bufs.
- `CAMERA_VK_GROUP=32x8` and the like sets the Vulkan shader's group size, to
  measure others.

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
