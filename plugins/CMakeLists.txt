
#
# Copyright 2020-2024 Toyota Connected North America
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

include_directories(
        ${CMAKE_CURRENT_SOURCE_DIR}/..
        ${PROJECT_BINARY_DIR}/config
        # ivi-homescreen shell root, so plugins resolve the ihs logging shim
        # "logging/logging.h" (ihs::log:: + IHS_DEBUG / IHS_TRACE).
        ${CMAKE_SOURCE_DIR}/shell
)

find_package(PkgConfig REQUIRED)

# The shell adds this folder before it calls enable_testing(), and a folder
# only inherits that from its parent when it is added.  Without this the
# plugins' add_test() calls are dropped and ctest never lists them.
if (BUILD_UNIT_TESTS)
    enable_testing()
endif ()

macro(ENABLE_PLUGIN plugin)

    string(TOUPPER ${plugin} ucase_plugin)

    set(ENABLE_PLUGIN_${ucase_plugin} ON)

    if (${plugin} MATCHES ".*_view")
        message(STATUS "View: ${plugin}")
    else ()
        message(STATUS "Plugin: ${plugin}")
    endif ()

    add_subdirectory(${plugin})

    target_compile_definitions(plugin_${plugin} PUBLIC ENABLE_PLUGIN_${ucase_plugin})

    add_sanitizers(plugin_${plugin})

    if (IPO_SUPPORT_RESULT)
        set_property(TARGET plugin_${plugin} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif ()


    target_link_libraries(plugins PUBLIC plugin_${plugin})

    target_compile_definitions(plugins PUBLIC ENABLE_PLUGIN_${ucase_plugin})

    #print_target_properties(plugin_${plugin})

endmacro(ENABLE_PLUGIN)

macro(PLUGIN_OPTION plugin description default)

    string(TOUPPER ${plugin} ucase_plugin)

    if (ENABLE_PLUGINS)
        option(BUILD_PLUGIN_${ucase_plugin} ${description} ${default})
    else ()
        set(BUILD_PLUGIN_${ucase_plugin} OFF)
    endif ()

    set(ENABLE_PLUGIN_${ucase_plugin} OFF)
    if (BUILD_PLUGIN_${ucase_plugin})
        ENABLE_PLUGIN(${plugin})
    endif ()

endmacro(PLUGIN_OPTION)

# target used at top level
add_library(plugins generated_plugin_registrant.cc)
target_include_directories(plugins PUBLIC . ${CMAKE_BINARY_DIR} ${PLUGINS_DIR})
target_link_libraries(plugins PUBLIC rapidjson flutter)
ihs_target_add_logging(plugins)

# Plugins
PLUGIN_OPTION(common "Includes Common Plugin" ON)

PLUGIN_OPTION(audioplayers_linux "Include Audioplayers Linux plugin" OFF)

PLUGIN_OPTION(camera "Include Camera plugin" OFF)

PLUGIN_OPTION(camera_pipewire "Include Camera Pipewire plugin" OFF)

# Wayland input/opaque region masks over the `comp_region` channel. Defines
# ENABLE_PLUGIN_COMP_REGION, which gates FlutterView::SetRegion/ClearRegion in
# the shell. Requires a Wayland backend; configure fails without one.
PLUGIN_OPTION(comp_region "Include Compositor Region plugin" OFF)

PLUGIN_OPTION(desktop_window_linux "Includes Desktop Window Linux Plugin" OFF)

PLUGIN_OPTION(file_selector "Include File Selector plugin" OFF)

# Gamepad input over the `gamepads` package's channel, backed by SDL3. Needed
# because libinput -- the shell's own input path -- deliberately ignores
# joysticks and gamepads, and Wayland has no gamepad protocol either.
PLUGIN_OPTION(gamepads_linux "Include Gamepads Linux plugin" OFF)

PLUGIN_OPTION(go_router "Includes Go Router Plugin" ON)

PLUGIN_OPTION(google_sign_in "Include Google Sign In manager" OFF)

PLUGIN_OPTION(integration_test "Included Flutter Integration Test support" OFF)

PLUGIN_OPTION(pdf "Include PDF plugin" OFF)

PLUGIN_OPTION(secure_storage "Includes Flutter Secure Storage" OFF)

PLUGIN_OPTION(url_launcher "Includes URL Launcher Plugin" OFF)

PLUGIN_OPTION(video_player_linux "Include Video Player plugin" OFF)

PLUGIN_OPTION(rive_text "Include Rive Text plugin" OFF)

PLUGIN_OPTION(webrtc "Include Webrtc plugin" OFF)

# TODO create source file for view

# Platform View Plugins

PLUGIN_OPTION(layer_playground_view "Include Layer Playground View plugin" OFF)

PLUGIN_OPTION(nav_render_view "Include Navigation Render View plugin" OFF)

PLUGIN_OPTION(webview_flutter_view "Includes WebView View Plugin" OFF)


#
# Configuration File
#
configure_file(config_plugins.h.in ${PROJECT_BINARY_DIR}/config/plugins.h)
