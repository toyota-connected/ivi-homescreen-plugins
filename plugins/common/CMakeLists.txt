
add_library(plugin_common STATIC
        json/json_utils.cc
        time/time_tools.cc
        string/string_tools.cc
        tools/encodable.cc
        tools/command.cc
        uuid/uuidxx.cc
)

target_include_directories(plugin_common PUBLIC . ${PROJECT_BINARY_DIR})
target_compile_definitions(plugin_common PUBLIC EGL_NO_X11)
target_link_libraries(plugin_common PUBLIC flutter toolchain::toolchain)
ihs_target_add_logging(plugin_common)
add_sanitizers(plugin_common)

pkg_check_modules(CURL IMPORTED_TARGET libcurl)
if (CURL_FOUND)
    add_library(plugin_common_curl STATIC curl_client/curl_client.cc)
    target_include_directories(plugin_common_curl PUBLIC . ${PROJECT_BINARY_DIR})
    target_link_libraries(plugin_common_curl PUBLIC PkgConfig::CURL toolchain::toolchain)
    ihs_target_add_logging(plugin_common_curl)
endif ()

pkg_check_modules(GLIB IMPORTED_TARGET glib-2.0)
if (GLIB_FOUND)
    add_library(plugin_common_glib STATIC glib/main_loop.cc glib/user_files.cc)
    target_include_directories(plugin_common_glib PUBLIC . ${PROJECT_BINARY_DIR})
    target_link_libraries(plugin_common_glib PUBLIC PkgConfig::GLIB toolchain::toolchain)
    add_sanitizers(plugin_common_glib)
    if (BUILD_UNIT_TESTS)
        add_subdirectory(glib/test)
    endif ()
endif ()

# What the camera plugins share: the device's orientation, the flash LED and
# the exposure (camera/device_orientation.h, flash_led.h, exposure.h).
pkg_check_modules(COMMON_GIO IMPORTED_TARGET gio-2.0)
if (COMMON_GIO_FOUND)
    add_library(plugin_common_camera STATIC
            camera/device_orientation.cc
            camera/exposure.cc
            camera/flash_led.cc
    )
    target_include_directories(plugin_common_camera PUBLIC . ${PROJECT_BINARY_DIR})
    target_link_libraries(plugin_common_camera PUBLIC PkgConfig::COMMON_GIO toolchain::toolchain)
    ihs_target_add_logging(plugin_common_camera)
    add_sanitizers(plugin_common_camera)
    if (BUILD_UNIT_TESTS)
        add_subdirectory(camera/test)
    endif ()
endif ()

# The GL context a plugin draws with (gl/gl_context.h).
pkg_check_modules(COMMON_GL IMPORTED_TARGET egl glesv2)
if (COMMON_GL_FOUND)
    add_library(plugin_common_gl STATIC gl/gl_context.cc)
    target_include_directories(plugin_common_gl PUBLIC . ${PROJECT_BINARY_DIR})
    target_link_libraries(plugin_common_gl PUBLIC flutter PkgConfig::COMMON_GL toolchain::toolchain)
    ihs_target_add_logging(plugin_common_gl)
    add_sanitizers(plugin_common_gl)
    if (BUILD_UNIT_TESTS)
        add_subdirectory(gl/test)
    endif ()
endif ()

# Vulkan helpers for plugins that give the engine VkImage textures
# (vulkan/dmabuf_import.h, group_size.h, handle_bits.h): ivi-homescreen's
# vendored Vulkan-Headers and the ihs ABI (ihs/platform_view.h) with its
# generated ihs_export.h.  No libvulkan link: entry points come from the
# shell's vkGetInstanceProcAddr.
add_library(plugin_common_vulkan STATIC vulkan/dmabuf_import.cc)
target_include_directories(plugin_common_vulkan PUBLIC
        .
        ${PROJECT_BINARY_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/Vulkan-Headers/include
        ${CMAKE_SOURCE_DIR}/shared/include
        ${CMAKE_BINARY_DIR}/shared/include)
target_link_libraries(plugin_common_vulkan PUBLIC toolchain::toolchain)
ihs_target_add_logging(plugin_common_vulkan)
add_sanitizers(plugin_common_vulkan)

# A camera's pictures: choosing a size and a rate, converting them, and drawing
# the preview with OpenGL or Vulkan (camera/camera_modes.h, nv12.h, i420.h,
# picture_rgb.h, preview_gl.h, vk_preview.h), and all of it for a plugin to
# give a camera's pictures to (camera/camera_view.h).
pkg_check_modules(COMMON_JPEG IMPORTED_TARGET libjpeg)
if (COMMON_GL_FOUND AND COMMON_GIO_FOUND AND COMMON_JPEG_FOUND AND GLIB_FOUND)
    add_library(plugin_common_camera_view STATIC
            camera/camera_modes.cc
            camera/camera_view.cc
            camera/i420.cc
            camera/nv12.cc
            camera/picture_rgb.cc
            camera/preview_gl.cc
            camera/vk_preview.cc
    )
    target_include_directories(plugin_common_camera_view PUBLIC . ${PROJECT_BINARY_DIR})
    target_link_libraries(plugin_common_camera_view PUBLIC
            PkgConfig::COMMON_GL
            PkgConfig::COMMON_JPEG
            flutter
            plugin_common
            plugin_common_camera
            plugin_common_gl
            plugin_common_glib
            plugin_common_vulkan
            toolchain::toolchain)
    ihs_target_add_logging(plugin_common_camera_view)
    add_sanitizers(plugin_common_camera_view)
endif ()

# Writes a camera's pictures and sound into an MP4 file with GStreamer
# (camera/video_recorder.h).  Without GStreamer it only says that it cannot.
pkg_check_modules(CAMERA_GST IMPORTED_TARGET
        gstreamer-1.0>=1.20 gstreamer-app-1.0 gstreamer-audio-1.0
        gstreamer-video-1.0)
add_library(plugin_common_camera_recorder STATIC
        camera/mp4_turn.cc
        camera/recording_timeline.cc
        camera/video_recorder.cc
)
target_include_directories(plugin_common_camera_recorder PUBLIC . ${PROJECT_BINARY_DIR})
target_link_libraries(plugin_common_camera_recorder PUBLIC toolchain::toolchain)
if (CAMERA_GST_FOUND)
    target_compile_definitions(plugin_common_camera_recorder PRIVATE CAMERA_GSTREAMER)
    target_link_libraries(plugin_common_camera_recorder PRIVATE PkgConfig::CAMERA_GST)
else ()
    message(STATUS "camera plugins: no GStreamer, so no video recording")
endif ()
ihs_target_add_logging(plugin_common_camera_recorder)
add_sanitizers(plugin_common_camera_recorder)

# What answers camera_linux, the Dart side, for a plugin to derive from
# (camera/camera_host.h).
if (TARGET plugin_common_camera_view)
    add_library(plugin_common_camera_host STATIC
            camera/camera_host.cc
            camera/camera_names.cc
            camera/camera_placement.cc
            camera/camera_recording.cc
            camera/device_controls.cc
            camera/messages.g.cc
    )
    target_include_directories(plugin_common_camera_host PUBLIC . ${PROJECT_BINARY_DIR})
    target_link_libraries(plugin_common_camera_host PUBLIC
            plugin_common_camera_recorder
            plugin_common_camera_view)
    ihs_target_add_logging(plugin_common_camera_host)
    add_sanitizers(plugin_common_camera_host)
endif ()

if (BUILD_UNIT_TESTS)
    add_subdirectory(curl_client/test)
    add_subdirectory(camera/test/camera_modes)
    add_subdirectory(camera/test/camera_names)
    add_subdirectory(camera/test/camera_placement)
    add_subdirectory(camera/test/camera_view)
    add_subdirectory(camera/test/device_controls)
    add_subdirectory(camera/test/i420)
    add_subdirectory(camera/test/nv12)
    add_subdirectory(camera/test/picture_rgb)
    add_subdirectory(camera/test/preview_gl)
    add_subdirectory(camera/test/recording_timeline)
    add_subdirectory(camera/test/video_recorder)
    add_subdirectory(camera/test/vk_preview)
endif ()