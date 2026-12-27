/*
 * Copyright 2020-2024 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <vector>

// GLES 2.0 headers only, on purpose.  The renderer runs on GLES 2.0-only GPUs
// (the Vivante GC NanoUltra in an i.MX8M Mini, for one), whose libGLESv2 may
// not export any GLES 3 entry point; a direct call to one would keep the
// whole process from loading.  The GLES 3 path reaches its functions through
// eglGetProcAddress (Gles3 below), and with only these headers a direct GLES 3
// call does not compile.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <glib.h>

#include <plugins/common/common.h>

namespace video_player_linux::nv12 {

// GLES 3.0 tokens the GLES 3 path uses (values from the Khronos registry).
namespace gles3 {
constexpr GLenum kPixelUnpackBuffer = 0x88EC;
constexpr GLenum kStreamDraw = 0x88E0;
constexpr GLenum kRed = 0x1903;
constexpr GLenum kR8 = 0x8229;
constexpr GLenum kRg = 0x8227;
constexpr GLenum kRg8 = 0x822B;
constexpr GLenum kUnpackRowLength = 0x0CF2;
constexpr GLenum kReadFramebuffer = 0x8CA8;
constexpr GLenum kDrawFramebuffer = 0x8CA9;
constexpr GLbitfield kMapWriteBit = 0x0002;
constexpr GLbitfield kMapInvalidateBufferBit = 0x0008;
}  // namespace gles3

// The GLES 3 entry points the GLES 3 path calls, resolved at run time.
struct Gles3 {
  using GenVertexArrays = void (*)(GLsizei, GLuint*);
  using BindVertexArray = void (*)(GLuint);
  using DeleteVertexArrays = void (*)(GLsizei, const GLuint*);
  using MapBufferRange = void* (*)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
  using UnmapBuffer = GLboolean (*)(GLenum);
  using BlitFramebuffer = void (*)(GLint,
                                   GLint,
                                   GLint,
                                   GLint,
                                   GLint,
                                   GLint,
                                   GLint,
                                   GLint,
                                   GLbitfield,
                                   GLenum);

  GenVertexArrays gen_vertex_arrays{};
  BindVertexArray bind_vertex_array{};
  DeleteVertexArrays delete_vertex_arrays{};
  MapBufferRange map_buffer_range{};
  UnmapBuffer unmap_buffer{};
  BlitFramebuffer blit_framebuffer{};

  // True when the current context is OpenGL ES 3.0 or later and every entry
  // point above resolved.
  bool Load() {
    const auto* version =
        reinterpret_cast<const char*>(glGetString(GL_VERSION));
    // "OpenGL ES <major>.<minor> ..." on every GLES implementation.
    constexpr std::string_view kPrefix = "OpenGL ES ";
    if (version == nullptr ||
        std::string_view(version).substr(0, kPrefix.size()) != kPrefix ||
        version[kPrefix.size()] < '3' || version[kPrefix.size()] > '9') {
      return false;
    }
    gen_vertex_arrays = reinterpret_cast<GenVertexArrays>(
        eglGetProcAddress("glGenVertexArrays"));
    bind_vertex_array = reinterpret_cast<BindVertexArray>(
        eglGetProcAddress("glBindVertexArray"));
    delete_vertex_arrays = reinterpret_cast<DeleteVertexArrays>(
        eglGetProcAddress("glDeleteVertexArrays"));
    map_buffer_range =
        reinterpret_cast<MapBufferRange>(eglGetProcAddress("glMapBufferRange"));
    unmap_buffer =
        reinterpret_cast<UnmapBuffer>(eglGetProcAddress("glUnmapBuffer"));
    blit_framebuffer = reinterpret_cast<BlitFramebuffer>(
        eglGetProcAddress("glBlitFramebuffer"));
    return gen_vertex_arrays && bind_vertex_array && delete_vertex_arrays &&
           map_buffer_range && unmap_buffer && blit_framebuffer;
  }
};

// The YUV to RGB conversion comes in as uniforms, chosen from the stream's
// colorimetry (dmabuf_import::YuvToRgb).
// GLSL ES 3.00 (the GLES 3 path).
static const GLchar* kVertexSource = R"glsl(#version 300 es
  precision highp float;

  layout(location = 0) in vec3 vertexPosition_modelspace;
  in vec2 texcoord;
  out vec2 Texcoord;
  void main()
  {
    Texcoord = texcoord;
    gl_Position.xyz = vertexPosition_modelspace;
    gl_Position.w = 1.0;
  }
)glsl";

static const GLchar* kFragmentSource = R"glsl(#version 300 es
  precision highp float;
  in vec2 Texcoord;
  uniform sampler2D textureY;
  uniform sampler2D textureUV;
  uniform mat3 yuvToRgb;
  uniform vec3 yuvOffset;
  layout(location = 0) out vec4 fragColor;
  void main() {
    vec2 coord = vec2(Texcoord.x, 1.0 - Texcoord.y);
    vec3 yuv = vec3(texture(textureY, coord).r,
                    texture(textureUV, coord).rg) - yuvOffset;
    fragColor = vec4(clamp(yuvToRgb * yuv, 0.0, 1.0), 1.0);
  }
)glsl";

// GLSL ES 1.00 (the GLES 2 path; also the fallback when the 3.00 program does
// not build).  Y is a GL_LUMINANCE texture, read from .r; the interleaved UV
// plane is GL_LUMINANCE_ALPHA, so U is .r and V is .a.
static const GLchar* kVertexSource100 = R"glsl(#version 100
  attribute vec3 vertexPosition_modelspace;
  attribute vec2 texcoord;
  varying vec2 Texcoord;
  void main()
  {
    Texcoord = texcoord;
    gl_Position = vec4(vertexPosition_modelspace, 1.0);
  }
)glsl";

static const GLchar* kFragmentSource100 = R"glsl(#version 100
  #ifdef GL_FRAGMENT_PRECISION_HIGH
  precision highp float;
  #else
  precision mediump float;
  #endif
  varying vec2 Texcoord;
  uniform sampler2D textureY;
  uniform sampler2D textureUV;
  uniform mat3 yuvToRgb;
  uniform vec3 yuvOffset;
  void main() {
    vec2 coord = vec2(Texcoord.x, 1.0 - Texcoord.y);
    vec3 yuv = vec3(texture2D(textureY, coord).r,
                    texture2D(textureUV, coord).ra) - yuvOffset;
    gl_FragColor = vec4(clamp(yuvToRgb * yuv, 0.0, 1.0), 1.0);
  }
)glsl";

// An imported dma-buf, sampled as an external texture: the driver converts
// YUV to RGB.  The picture settings come in as uniforms, for RGB
// (dmabuf_import::RgbBalance).  GLSL ES 1.00, which both GLES 2 and 3
// contexts accept.
static const GLchar* kFragmentSourceExternal = R"glsl(#version 100
  #extension GL_OES_EGL_image_external : require
  precision mediump float;
  varying vec2 Texcoord;
  uniform samplerExternalOES textureExt;
  uniform mat3 rgbMatrix;
  uniform vec3 rgbOffset;
  void main() {
    vec2 coord = vec2(Texcoord.x, 1.0 - Texcoord.y);
    vec3 rgb = rgbMatrix * texture2D(textureExt, coord).rgb + rgbOffset;
    gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
  }
)glsl";

// An imported dma-buf as separate planes: Y an R8 texture, the interleaved
// UV plane a GR88 one (U in red, V in green).  The conversion comes in as a
// uniform, chosen from the stream's colorimetry.  mediump is ample for 8-bit
// planes and cheaper on some GPUs.  GLSL ES 1.00, which both GLES 2 and 3
// contexts accept.
static const GLchar* kFragmentSourcePlanes = R"glsl(#version 100
  precision mediump float;
  varying vec2 Texcoord;
  uniform sampler2D textureY;
  uniform sampler2D textureUV;
  uniform mat3 yuvToRgb;
  uniform vec3 yuvOffset;
  void main() {
    vec2 coord = vec2(Texcoord.x, 1.0 - Texcoord.y);
    vec3 yuv = vec3(texture2D(textureY, coord).r,
                    texture2D(textureUV, coord).rg) - yuvOffset;
    gl_FragColor = vec4(clamp(yuvToRgb * yuv, 0.0, 1.0), 1.0);
  }
)glsl";

// As kFragmentSourcePlanes for I420: Y, U and V each an R8 texture.
static const GLchar* kFragmentSourcePlanes3 = R"glsl(#version 100
  precision mediump float;
  varying vec2 Texcoord;
  uniform sampler2D textureY;
  uniform sampler2D textureU;
  uniform sampler2D textureV;
  uniform mat3 yuvToRgb;
  uniform vec3 yuvOffset;
  void main() {
    vec2 coord = vec2(Texcoord.x, 1.0 - Texcoord.y);
    vec3 yuv = vec3(texture2D(textureY, coord).r, texture2D(textureU, coord).r,
                    texture2D(textureV, coord).r) - yuvOffset;
    gl_FragColor = vec4(clamp(yuvToRgb * yuv, 0.0, 1.0), 1.0);
  }
)glsl";

class Shader {
 public:
  GLuint textureId{};
  GLuint framebuffer{};
  GLuint backTextureId{};
  GLuint backFramebuffer{};
  GLuint program{};
  // The size of the frames loaded, and the size they are converted at: the
  // same until resize_source() or resize_target().
  GLsizei width{}, height{};
  GLsizei target_width{}, target_height{};
  bool double_buffer{};

  /// Must be called with the texture context current.  Check valid()
  /// afterwards: false when no shader program could be built.
  Shader(GLsizei _width, GLsizei _height, bool _double_buffer = false)
      : width(_width),
        height(_height),
        target_width(_width),
        target_height(_height) {
    // The GLES 3 path when the context and its entry points allow it; the
    // GLES 2 path otherwise, or when VIDEO_PLAYER_FORCE_GLES2 is set (to test
    // that path on a GLES 3 GPU).
    const char* force = std::getenv("VIDEO_PLAYER_FORCE_GLES2");
    const bool forced_gles2 =
        force != nullptr && *force != '\0' && std::string_view(force) != "0";
    gles3_ = !forced_gles2 && gl3_.Load();

    if (gles3_) {
      program = load_shaders(kVertexSource, kFragmentSource);
      if (program == 0) {
        ihs::log::warn(
            "[VideoPlayer] GLSL ES 3.00 program did not build; "
            "using the GLES 2 path");
        gles3_ = false;
      }
    }
    if (!gles3_) {
      program = load_shaders(kVertexSource100, kFragmentSource100);
    }
    if (program == 0) {
      return;  // valid() is false; the caller fails the player
    }
    use_pbo_ = gles3_ && choose_pbo_upload();
    ihs::log::info("[VideoPlayer] NV12 renderer: {}",
                   !gles3_    ? "GLES 2"
                   : use_pbo_ ? "GLES 3 (PBO upload)"
                              : "GLES 3 (direct upload)");
    // The back-to-front copy needs glBlitFramebuffer, which is GLES 3.
    double_buffer = _double_buffer && gles3_;
    if (_double_buffer && !double_buffer) {
      ihs::log::warn(
          "[VideoPlayer] double buffering needs GLES 3; single-buffered");
    }

    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);

    if (gles3_) {
      gl3_.gen_vertex_arrays(1, &vertex_arr_id_);
      gl3_.bind_vertex_array(vertex_arr_id_);
    }

    texY = glGetUniformLocation(program, "textureY");
    texUV = glGetUniformLocation(program, "textureUV");
    matrix_ = glGetUniformLocation(program, "yuvToRgb");
    offset_ = glGetUniformLocation(program, "yuvOffset");
    glUseProgram(program);

    glGenTextures(2, &innerTexture[0]);
    glGenTextures(1, &textureId);

    // Initialize front texture with black pixels to prevent stale content
    auto front_size =
        static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
    auto* black_pixels = new unsigned char[front_size]();
    glBindTexture(GL_TEXTURE_2D, textureId);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, black_pixels);
    delete[] black_pixels;
    glBindTexture(GL_TEXTURE_2D, 0);

    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           textureId, 0);

    auto status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
      ihs::log::error("FramebufferStatus: 0x{:X}", status);
    }

    if (double_buffer) {
      // Back buffer for double-buffered rendering
      glGenFramebuffers(1, &backFramebuffer);
      glBindFramebuffer(GL_FRAMEBUFFER, backFramebuffer);

      glGenTextures(1, &backTextureId);
      glBindTexture(GL_TEXTURE_2D, backTextureId);
      glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      auto back_size =
          static_cast<size_t>(width) * static_cast<size_t>(height) * 4;
      auto* back_black = new unsigned char[back_size]();
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
                   GL_UNSIGNED_BYTE, back_black);
      delete[] back_black;
      glBindTexture(GL_TEXTURE_2D, 0);

      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, backTextureId, 0);

      auto backStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      if (backStatus != GL_FRAMEBUFFER_COMPLETE) {
        ihs::log::error("Back FramebufferStatus: 0x{:X}", backStatus);
      }
    }

    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);

    glGenBuffers(1, &vertex_buffer_);
    glBindBuffer(GL_ARRAY_BUFFER, vertex_buffer_);
    static constexpr GLfloat g_vertex_buffer_data[] = {
        -1.0f, 1.0f,  0.0f, 1.0f,  1.0f,  0.0f, 1.0f,  -1.0f, 0.0f,
        1.0f,  -1.0f, 0.0f, -1.0f, -1.0f, 0.0f, -1.0f, 1.0f,  0.0f,
    };
    glBufferData(GL_ARRAY_BUFFER, sizeof(g_vertex_buffer_data),
                 g_vertex_buffer_data, GL_STATIC_DRAW);

    glGenBuffers(1, &coord_buffer_);
    glBindBuffer(GL_ARRAY_BUFFER, coord_buffer_);
    static constexpr GLfloat coord_buffer_data[] = {
        0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f,
    };
    glBufferData(GL_ARRAY_BUFFER, sizeof(coord_buffer_data), coord_buffer_data,
                 GL_STATIC_DRAW);

    glEnableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, vertex_buffer_);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glEnableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, coord_buffer_);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glDisableVertexAttribArray(0);

    glFlush();

    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    allocate_planes();

    if (use_pbo_) {
      // Double-buffered PBOs for asynchronous upload (ping-pong).
      glGenBuffers(2, pbo_y_);
      glGenBuffers(2, pbo_uv_);
    }
  }

  ~Shader() {
    if (program == 0) {
      return;  // nothing past the program was created
    }
    if (use_pbo_) {
      glDeleteBuffers(2, pbo_uv_);
      glDeleteBuffers(2, pbo_y_);
    }
    if (gles3_) {
      gl3_.delete_vertex_arrays(1, &vertex_arr_id_);
    }
    glDeleteBuffers(1, &coord_buffer_);
    glDeleteBuffers(1, &vertex_buffer_);
    glDeleteProgram(program);
    if (external_program_ != 0) {
      glDeleteProgram(external_program_);
    }
    if (planes_program_ != 0) {
      glDeleteProgram(planes_program_);
    }
    if (planes3_program_ != 0) {
      glDeleteProgram(planes3_program_);
    }
    if (double_buffer) {
      glDeleteTextures(1, &backTextureId);
      glDeleteFramebuffers(1, &backFramebuffer);
    }
    glDeleteTextures(1, &textureId);
    glDeleteTextures(2, &innerTexture[0]);
    glDeleteFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }

  /// False when neither the GLSL ES 3.00 nor the 1.00 program could be built.
  [[nodiscard]] bool valid() const { return program != 0; }

  /// Bind the vertex array state before drawing; a no-op on the GLES 2 path,
  /// which sets its attributes on every draw.
  void bind_vertex_array() const {
    if (gles3_) {
      gl3_.bind_vertex_array(vertex_arr_id_);
    }
  }

  void blit_to_front() const {
    // double_buffer is only ever true on the GLES 3 path.
    glBindFramebuffer(gles3::kReadFramebuffer, backFramebuffer);
    glBindFramebuffer(gles3::kDrawFramebuffer, framebuffer);
    gl3_.blit_framebuffer(0, 0, target_width, target_height, 0, 0, target_width,
                          target_height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(gles3::kReadFramebuffer, 0);
    glBindFramebuffer(gles3::kDrawFramebuffer, 0);
    glFlush();
  }

  // The frames to load are |w| x |h| from now on.  The target keeps its size.
  void resize_source(const GLsizei w, const GLsizei h) {
    if (w == width && h == height) {
      return;
    }
    width = w;
    height = h;
    allocate_planes();
  }

  // Converts at |w| x |h| from the next draw on, into a new texture.  Returns
  // the one drawn into until now, for the caller to delete once the engine is
  // done with it, or 0 when the GPU refuses the new one and nothing changed.
  GLuint resize_target(const GLsizei w, const GLsizei h) {
    const GLuint front = make_target(framebuffer, textureId, w, h);
    if (front == 0) {
      return 0;
    }
    if (double_buffer) {
      const GLuint back = make_target(backFramebuffer, backTextureId, w, h);
      if (back == 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, textureId, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteTextures(1, &front);
        return 0;
      }
      glDeleteTextures(1, &backTextureId);
      backTextureId = back;
    }
    const GLuint replaced = textureId;
    textureId = front;
    target_width = w;
    target_height = h;
    return replaced;
  }

  /// @brief Return the framebuffer to render into — back when double-buffered,
  ///        front (Flutter texture) when single-buffered.
  [[nodiscard]] GLuint render_target() const {
    return double_buffer ? backFramebuffer : framebuffer;
  }

  /**
   * @brief Load NV12 pixels: through PBOs or directly on GLES 3, directly
   *        on GLES 2.
   * @param[in] y_buf  Pointer to Y plane data
   * @param[in] uv_buf Pointer to UV plane data
   * @param[in] y_p_s  Y pixel stride (unused)
   * @param[in] y_s    Y row stride in bytes
   * @param[in] uv_p_s UV pixel stride (unused)
   * @param[in] uv_s   UV row stride in bytes
   */
  void load_pixels(gpointer y_buf,
                   gpointer uv_buf,
                   const GLsizei y_p_s,
                   const GLsizei y_s,
                   const GLsizei uv_p_s,
                   const GLsizei uv_s) {
    (void)y_p_s;
    (void)uv_p_s;
    IHS_TRACE("[VideoPlayer] load_pixels");

    const GLuint target_fb = render_target();
    glBindFramebuffer(GL_FRAMEBUFFER, target_fb);

    if (use_pbo_) {
      load_pixels_pbo(y_buf, uv_buf, y_s, uv_s);
    } else if (gles3_) {
      load_pixels_gles3_direct(y_buf, uv_buf, y_s, uv_s);
    } else {
      load_pixels_gles2(y_buf, uv_buf, y_s, uv_s);
    }

    auto fbo_status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fbo_status != GL_FRAMEBUFFER_COMPLETE)
      ihs::log::error("[VideoPlayer] Framebuffer is not complete: 0x{:X}",
                      fbo_status);

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }

  GLuint load_shaders(const GLchar* vsource, const GLchar* fsource) {
    GLint result;
    GLsizei length;
    std::array<GLchar, 1000> info{};

    vertex_shader_ = glCreateShader(GL_VERTEX_SHADER);
    glShaderSource(vertex_shader_, 1, &vsource, nullptr);
    glCompileShader(vertex_shader_);
    glGetShaderiv(vertex_shader_, GL_COMPILE_STATUS, &result);
    if (result == GL_FALSE) {
      glGetShaderInfoLog(vertex_shader_, info.size(), &length, info.data());
      ihs::log::error("Failed to compile {}", std::string(info.data(), length));
      glDeleteShader(vertex_shader_);
      return 0;
    }

    fragment_shader_ = glCreateShader(GL_FRAGMENT_SHADER);
    glShaderSource(fragment_shader_, 1, &fsource, nullptr);
    glCompileShader(fragment_shader_);
    glGetShaderiv(fragment_shader_, GL_COMPILE_STATUS, &result);
    if (result == GL_FALSE) {
      glGetShaderInfoLog(fragment_shader_, info.size(), &length, info.data());
      ihs::log::error("Failed to compile {}", std::string(info.data(), length));
      glDeleteShader(vertex_shader_);
      glDeleteShader(fragment_shader_);
      return 0;
    }

    const GLuint shaderProgram = glCreateProgram();
    glAttachShader(shaderProgram, vertex_shader_);
    glAttachShader(shaderProgram, fragment_shader_);
    // Both programs read position from slot 0 and texcoord from slot 1, which
    // is where draw_core() points them.
    glBindAttribLocation(shaderProgram, 0, "vertexPosition_modelspace");
    glBindAttribLocation(shaderProgram, 1, "texcoord");
    glLinkProgram(shaderProgram);

    glGetProgramiv(shaderProgram, GL_LINK_STATUS, &result);
    if (result == GL_FALSE) {
      glGetProgramInfoLog(shaderProgram, info.size(), &length, info.data());
      ihs::log::error("Fail to link {}", std::string(info.data(), length));
      glDeleteProgram(shaderProgram);
      glDeleteShader(vertex_shader_);
      glDeleteShader(fragment_shader_);
      return 0;
    }

    glDetachShader(shaderProgram, vertex_shader_);
    glDetachShader(shaderProgram, fragment_shader_);
    glDeleteShader(vertex_shader_);
    glDeleteShader(fragment_shader_);
    return shaderProgram;
  }

  // Draws the uploaded planes, converting with |matrix| (column-major) and
  // |offset|.
  void draw_core(const GLfloat* matrix, const GLfloat* offset) const {
    glUseProgram(program);
    // Here, not where the planes are uploaded: the program in use there may be
    // another player's.
    glUniform1i(texY, 0);
    glUniform1i(texUV, 1);
    glUniformMatrix3fv(matrix_, 1, GL_FALSE, matrix);
    glUniform3fv(offset_, 1, offset);
    draw_with(program);
  }

  // Draws the full-screen quad with |prog|, which reads position from slot 0
  // and texcoord from slot 1.
  void draw_with(GLuint prog) const {
    IHS_TRACE("[VideoPlayer] draw_core");
    glViewport(0, 0, target_width, target_height);
    // No clear: the quad covers the target with opaque pixels, and the
    // engine may sample this texture from its own context mid-draw (a
    // single-buffered target); a clear would show it a transparent frame.
    glUseProgram(prog);

    glEnableVertexAttribArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, vertex_buffer_);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);

    glEnableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, coord_buffer_);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

    glDrawArrays(GL_TRIANGLES, 0, 6);

    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);

    // glFlush submits commands without blocking — glFinish would stall the
    // CPU until the GPU is done, destroying any pipeline overlap.
    glFlush();
  }

  // Draws external texture |tex| (an imported dma-buf) into the render
  // target, its RGB put through |matrix| (column-major) and |offset|.  False
  // if the external program cannot be built; the caller then stops importing.
  bool draw_external(GLuint tex, const GLfloat* matrix, const GLfloat* offset) {
    if (external_program_ == 0) {
      if (external_failed_) {
        return false;
      }
      external_program_ =
          load_shaders(kVertexSource100, kFragmentSourceExternal);
      if (external_program_ == 0) {
        external_failed_ = true;
        return false;
      }
      external_sampler_ = glGetUniformLocation(external_program_, "textureExt");
      external_matrix_ = glGetUniformLocation(external_program_, "rgbMatrix");
      external_offset_ = glGetUniformLocation(external_program_, "rgbOffset");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, render_target());
    glUseProgram(external_program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glUniform1i(external_sampler_, 0);
    glUniformMatrix3fv(external_matrix_, 1, GL_FALSE, matrix);
    glUniform3fv(external_offset_, 1, offset);
    draw_with(external_program_);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    return true;
  }

  // Draws an imported frame's Y (R8) and UV (GR88) textures into the render
  // target, converting with |matrix| (column-major) and |offset|.  False if
  // the program cannot be built; the caller then stops importing.
  bool draw_planes(GLuint tex_y,
                   GLuint tex_uv,
                   const GLfloat* matrix,
                   const GLfloat* offset) {
    if (planes_program_ == 0) {
      if (planes_failed_) {
        return false;
      }
      planes_program_ = load_shaders(kVertexSource100, kFragmentSourcePlanes);
      if (planes_program_ == 0) {
        planes_failed_ = true;
        return false;
      }
      planes_y_ = glGetUniformLocation(planes_program_, "textureY");
      planes_uv_ = glGetUniformLocation(planes_program_, "textureUV");
      planes_matrix_ = glGetUniformLocation(planes_program_, "yuvToRgb");
      planes_offset_ = glGetUniformLocation(planes_program_, "yuvOffset");
    }
    glBindFramebuffer(GL_FRAMEBUFFER, render_target());
    glUseProgram(planes_program_);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex_y);
    glUniform1i(planes_y_, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, tex_uv);
    glUniform1i(planes_uv_, 1);
    glUniformMatrix3fv(planes_matrix_, 1, GL_FALSE, matrix);
    glUniform3fv(planes_offset_, 1, offset);
    draw_with(planes_program_);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    return true;
  }

  // As draw_planes for I420: Y, U and V in three R8 textures.
  bool draw_planes3(GLuint tex_y,
                    GLuint tex_u,
                    GLuint tex_v,
                    const GLfloat* matrix,
                    const GLfloat* offset) {
    if (planes3_program_ == 0) {
      if (planes3_failed_) {
        return false;
      }
      planes3_program_ = load_shaders(kVertexSource100, kFragmentSourcePlanes3);
      if (planes3_program_ == 0) {
        planes3_failed_ = true;
        return false;
      }
    }
    const GLuint prog = planes3_program_;
    glBindFramebuffer(GL_FRAMEBUFFER, render_target());
    glUseProgram(prog);
    const GLuint tex[] = {tex_y, tex_u, tex_v};
    const char* names[] = {"textureY", "textureU", "textureV"};
    for (GLint i = 0; i < 3; ++i) {
      glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(i));
      glBindTexture(GL_TEXTURE_2D, tex[i]);
      glUniform1i(glGetUniformLocation(prog, names[i]), i);
    }
    glUniformMatrix3fv(glGetUniformLocation(prog, "yuvToRgb"), 1, GL_FALSE,
                       matrix);
    glUniform3fv(glGetUniformLocation(prog, "yuvOffset"), 1, offset);
    draw_with(prog);
    for (GLint i = 2; i >= 0; --i) {
      glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(i));
      glBindTexture(GL_TEXTURE_2D, 0);
    }
    return true;
  }

  void load_rgb_pixels(gpointer data) const {
    IHS_DEBUG("[VideoPlayer] load_rgb_pixels");
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textureId);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width, height, 0, GL_RGB,
                 GL_UNSIGNED_BYTE, data);
    if (gles3_) {
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                      GL_LINEAR_MIPMAP_LINEAR);
      glGenerateMipmap(GL_TEXTURE_2D);
    } else {
      // GLES 2 cannot repeat or mipmap a non-power-of-two texture.
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    }
  }

 private:
  // A |w| x |h| texture attached to |fbo| in place of |current|, or 0 with
  // |current| still attached.  Its content is undefined until it is drawn.
  static GLuint make_target(const GLuint fbo,
                            const GLuint current,
                            const GLsizei w,
                            const GLsizei h) {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                             GL_TEXTURE_2D, current, 0);
      glDeleteTextures(1, &texture);
      texture = 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return texture;
  }

  // VIDEO_PLAYER_UPLOAD=pbo or direct overrides.  Otherwise PBOs, except on
  // Vivante: its driver serves a PBO upload far slower than a direct one (17
  // against 60 fps for 720p on an i.MX 8M Plus).
  static bool choose_pbo_upload() {
    if (const char* env = std::getenv("VIDEO_PLAYER_UPLOAD")) {
      const std::string_view mode(env);
      if (mode == "pbo") {
        return true;
      }
      if (mode == "direct") {
        return false;
      }
      ihs::log::warn(
          "[VideoPlayer] VIDEO_PLAYER_UPLOAD={}: expected pbo or "
          "direct; ignored",
          mode);
    }
    const auto* vendor = reinterpret_cast<const char*>(glGetString(GL_VENDOR));
    return vendor == nullptr ||
           std::string_view(vendor).find("Vivante") == std::string_view::npos;
  }

  void load_pixels_pbo(gpointer y_buf,
                       gpointer uv_buf,
                       const GLsizei y_s,
                       const GLsizei uv_s) {
    const auto y_plane_size =
        static_cast<GLsizeiptr>(y_s) * static_cast<GLsizeiptr>(height);
    const auto uv_plane_size =
        static_cast<GLsizeiptr>(uv_s) * static_cast<GLsizeiptr>(uv_height_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // --- Y plane ---
    glBindBuffer(gles3::kPixelUnpackBuffer, pbo_y_[pbo_index_]);
    // Orphan the old storage so the copy does not wait on the last upload.
    glBufferData(gles3::kPixelUnpackBuffer, y_plane_size, nullptr,
                 gles3::kStreamDraw);
    void* y_mapped = gl3_.map_buffer_range(
        gles3::kPixelUnpackBuffer, 0, y_plane_size,
        gles3::kMapWriteBit | gles3::kMapInvalidateBufferBit);
    if (y_mapped) {
      std::memcpy(y_mapped, y_buf, static_cast<size_t>(y_plane_size));
      gl3_.unmap_buffer(gles3::kPixelUnpackBuffer);
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, innerTexture[0]);
    glPixelStorei(gles3::kUnpackRowLength, y_s);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, gles3::kRed,
                    GL_UNSIGNED_BYTE, nullptr);

    // --- UV plane ---
    glBindBuffer(gles3::kPixelUnpackBuffer, pbo_uv_[pbo_index_]);
    glBufferData(gles3::kPixelUnpackBuffer, uv_plane_size, nullptr,
                 gles3::kStreamDraw);
    void* uv_mapped = gl3_.map_buffer_range(
        gles3::kPixelUnpackBuffer, 0, uv_plane_size,
        gles3::kMapWriteBit | gles3::kMapInvalidateBufferBit);
    if (uv_mapped) {
      std::memcpy(uv_mapped, uv_buf, static_cast<size_t>(uv_plane_size));
      gl3_.unmap_buffer(gles3::kPixelUnpackBuffer);
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, innerTexture[1]);
    glPixelStorei(gles3::kUnpackRowLength, uv_s / 2);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uv_width_, uv_height_, gles3::kRg,
                    GL_UNSIGNED_BYTE, nullptr);

    glPixelStorei(gles3::kUnpackRowLength, 0);
    glBindBuffer(gles3::kPixelUnpackBuffer, 0);
    pbo_index_ = 1 - pbo_index_;
  }

  // Straight from the mapped frame; GL_UNPACK_ROW_LENGTH skips row padding.
  void load_pixels_gles3_direct(gpointer y_buf,
                                gpointer uv_buf,
                                const GLsizei y_s,
                                const GLsizei uv_s) {
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, innerTexture[0]);
    glPixelStorei(gles3::kUnpackRowLength, y_s);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, gles3::kRed,
                    GL_UNSIGNED_BYTE, y_buf);

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, innerTexture[1]);
    glPixelStorei(gles3::kUnpackRowLength, uv_s / 2);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uv_width_, uv_height_, gles3::kRg,
                    GL_UNSIGNED_BYTE, uv_buf);

    glPixelStorei(gles3::kUnpackRowLength, 0);
  }

  // GLES 2 has no pixel-unpack buffers and no GL_UNPACK_ROW_LENGTH: update the
  // textures allocated in the constructor in place, repacking a plane only
  // when its rows are padded.
  void load_pixels_gles2(gpointer y_buf,
                         gpointer uv_buf,
                         const GLsizei y_s,
                         const GLsizei uv_s) {
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, innerTexture[0]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_LUMINANCE,
                    GL_UNSIGNED_BYTE,
                    packed_rows(y_buf, y_s, width, height, repack_y_));

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, innerTexture[1]);
    glTexSubImage2D(
        GL_TEXTURE_2D, 0, 0, 0, uv_width_, uv_height_, GL_LUMINANCE_ALPHA,
        GL_UNSIGNED_BYTE,
        packed_rows(uv_buf, uv_s, uv_width_ * 2, uv_height_, repack_uv_));
  }

  // The plane textures, once for a frame size; each frame updates them in
  // place.  Re-specifying them per frame makes some drivers reallocate each
  // time.
  void allocate_planes() {
    uv_width_ = (width + 1) / 2;
    uv_height_ = (height + 1) / 2;
    const GLint y_internal =
        gles3_ ? static_cast<GLint>(gles3::kR8) : GL_LUMINANCE;
    const GLenum y_format = gles3_ ? gles3::kRed : GL_LUMINANCE;
    const GLint uv_internal =
        gles3_ ? static_cast<GLint>(gles3::kRg8) : GL_LUMINANCE_ALPHA;
    const GLenum uv_format = gles3_ ? gles3::kRg : GL_LUMINANCE_ALPHA;
    glBindTexture(GL_TEXTURE_2D, innerTexture[0]);
    set_plane_sampling();
    glTexImage2D(GL_TEXTURE_2D, 0, y_internal, width, height, 0, y_format,
                 GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, innerTexture[1]);
    set_plane_sampling();
    glTexImage2D(GL_TEXTURE_2D, 0, uv_internal, uv_width_, uv_height_, 0,
                 uv_format, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
  }

  static void set_plane_sampling() {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  }

  /// @p src as is when its rows are @p row_bytes apart already; otherwise the
  /// @p rows rows copied without their padding into @p scratch.
  static const void* packed_rows(gpointer src,
                                 const GLsizei stride,
                                 const GLsizei row_bytes,
                                 const GLsizei rows,
                                 std::vector<uint8_t>& scratch) {
    if (stride == row_bytes) {
      return src;
    }
    const auto row = static_cast<size_t>(row_bytes);
    scratch.resize(row * static_cast<size_t>(rows));
    const auto* in = static_cast<const uint8_t*>(src);
    for (size_t i = 0; i < static_cast<size_t>(rows); ++i) {
      std::memcpy(scratch.data() + i * row,
                  in + i * static_cast<size_t>(stride), row);
    }
    return scratch.data();
  }

  bool gles3_{false};
  GLuint external_program_{0};
  GLint external_matrix_{-1};
  GLint external_offset_{-1};
  GLint external_sampler_{-1};
  bool external_failed_{false};
  GLuint planes_program_{0};
  GLint planes_y_{-1};
  GLint planes_uv_{-1};
  GLint planes_matrix_{-1};
  GLint planes_offset_{-1};
  bool planes_failed_{false};
  GLuint planes3_program_{0};
  bool planes3_failed_{false};
  bool use_pbo_{false};
  Gles3 gl3_{};
  GLuint vertex_arr_id_{};

  GLint texY{};
  GLint texUV{};
  GLint matrix_{-1};
  GLint offset_{-1};
  GLuint innerTexture[2]{};

  GLuint vertex_shader_{};
  GLuint fragment_shader_{};

  GLuint vertex_buffer_{};
  GLuint coord_buffer_{};

  // PBO upload: double-buffered pixel-unpack buffers
  GLuint pbo_y_[2]{};
  GLuint pbo_uv_[2]{};
  int pbo_index_{0};

  // Chroma plane size; GLES 2: scratch for repacking padded rows
  GLsizei uv_width_{};
  GLsizei uv_height_{};
  std::vector<uint8_t> repack_y_;
  std::vector<uint8_t> repack_uv_;
};

}  // namespace video_player_linux::nv12
