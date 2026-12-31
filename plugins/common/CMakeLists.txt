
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

if (BUILD_UNIT_TESTS)
    add_subdirectory(curl_client/test)
endif ()