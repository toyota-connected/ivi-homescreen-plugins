#
# Copyright 2026 Toyota Connected North America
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

# Fails the build when the plugin library imports a GLES 3 entry point
# directly.  A GLES 2.0-only libGLESv2 may not export them, and one such
# import keeps the whole process from loading.  nv12.h reaches them through
# eglGetProcAddress instead.
#
# cmake -DNM=<nm> -DLIB=<library> -P check_gles2_imports.cmake

if (NOT NM OR NOT EXISTS "${NM}")
    message(WARNING "check_gles2_imports: no nm (${NM}); skipped")
    return()
endif ()

execute_process(COMMAND "${NM}" -u "${LIB}"
        OUTPUT_VARIABLE _undefined
        RESULT_VARIABLE _rc)
if (NOT _rc EQUAL 0)
    message(FATAL_ERROR "check_gles2_imports: ${NM} -u ${LIB} failed (${_rc})")
endif ()

set(_found "")
foreach (_symbol glGenVertexArrays glBindVertexArray glDeleteVertexArrays
        glMapBufferRange glUnmapBuffer glBlitFramebuffer)
    if (_undefined MATCHES "[ \t]U[ \t]+${_symbol}\n")
        list(APPEND _found ${_symbol})
    endif ()
endforeach ()

if (_found)
    message(FATAL_ERROR
            "video_player_linux imports GLES 3 entry points directly: ${_found}. "
            "Resolve them with eglGetProcAddress (see nv12.h) so the plugin "
            "loads on GLES 2.0-only drivers.")
endif ()
