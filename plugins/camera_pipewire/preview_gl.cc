/*
 * Copyright 2026 Toyota Connected North America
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

#include "preview_gl.h"

#include <array>
#include <cstring>
#include <mutex>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>

#include "logging/logging.h"

namespace {

// DRM_FORMAT_ABGR8888, without libdrm: R G B A in memory, one texel for each
// Y0 U Y1 V of YUY2.
constexpr EGLint kDrmFormatAbgr8888 = 0x34324241;
// DRM_FORMAT_R8 and DRM_FORMAT_GR88: NV12's Y plane, and its UV plane with U
// as red and V as green.
constexpr EGLint kDrmFormatR8 = 0x20203852;
constexpr EGLint kDrmFormatGr88 = 0x38385247;

PFNEGLCREATEIMAGEKHRPROC create_image;
PFNEGLDESTROYIMAGEKHRPROC destroy_image;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target_texture;

// Whether |name| is a whole word of |extensions|.
bool HasExtension(const char* extensions, const char* name) {
  if (extensions == nullptr) {
    return false;
  }
  const size_t length = std::strlen(name);
  for (const char* p = extensions; (p = std::strstr(p, name)) != nullptr;
       p += length) {
    if ((p == extensions || p[-1] == ' ') &&
        (p[length] == ' ' || p[length] == '\0')) {
      return true;
    }
  }
  return false;
}

constexpr GLuint kPositionAttribute = 0;

// A triangle strip over the whole framebuffer.
constexpr std::array<GLfloat, 8> kQuad = {-1, -1, 1, -1, -1, 1, 1, 1};

constexpr char kVertexShader[] = R"(
attribute vec2 a_position;
void main() {
  gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

// Each pixel is read from the middle of its texel, which is exact whatever the
// filter and the precision of the varyings: nothing is interpolated.  The
// pixel's column picks Y0 or Y1 from the texel's Y0 U Y1 V.  BT.601, limited
// range, the same as the CPU conversion for the image stream and pictures.
constexpr char kYuy2Shader[] = R"(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
uniform sampler2D u_source;
uniform vec2 u_source_size;
void main() {
  vec2 pixel = floor(gl_FragCoord.xy);
  float pair = floor(pixel.x / 2.0);
  vec4 texel = texture2D(u_source,
                         (vec2(pair, pixel.y) + 0.5) / u_source_size);
  float y = (pixel.x - pair * 2.0) < 0.5 ? texel.r : texel.b;
  float c = y - 16.0 / 255.0;
  float d = texel.g - 128.0 / 255.0;
  float e = texel.a - 128.0 / 255.0;
  vec3 rgb = vec3(1.164 * c + 1.596 * e,
                  1.164 * c - 0.392 * d - 0.813 * e,
                  1.164 * c + 2.017 * d);
  gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)";

// Y from its own texture, and U and V from the texel of the pixel's two by two,
// each read from the middle of its texel as for YUY2.  The same BT.601.
constexpr char kNv12Shader[] = R"(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
uniform sampler2D u_source;
uniform sampler2D u_chroma;
uniform vec2 u_source_size;
uniform vec2 u_chroma_size;
// 1 where V is in green, as imported; 0 where it is in alpha, as copied.
uniform float u_chroma_green;
void main() {
  vec2 pixel = floor(gl_FragCoord.xy);
  float y = texture2D(u_source, (pixel + 0.5) / u_source_size).r;
  vec4 uv = texture2D(u_chroma,
                      (floor(pixel / 2.0) + 0.5) / u_chroma_size);
  float c = y - 16.0 / 255.0;
  float d = uv.r - 128.0 / 255.0;
  float e = mix(uv.a, uv.g, u_chroma_green) - 128.0 / 255.0;
  vec3 rgb = vec3(1.164 * c + 1.596 * e,
                  1.164 * c - 0.392 * d - 0.813 * e,
                  1.164 * c + 2.017 * d);
  gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)";

constexpr char kRgbShader[] = R"(
#ifdef GL_FRAGMENT_PRECISION_HIGH
precision highp float;
#else
precision mediump float;
#endif
uniform sampler2D u_source;
uniform vec2 u_source_size;
void main() {
  vec2 pixel = floor(gl_FragCoord.xy);
  gl_FragColor = vec4(texture2D(u_source, (pixel + 0.5) / u_source_size).rgb,
                      1.0);
}
)";

// The source texture's format: two pixels to a texel for YUY2, one byte of Y
// for NV12.
GLenum SourceFormat(const CameraFormat format) {
  switch (format) {
    case CameraFormat::kYuy2:
      return GL_RGBA;
    case CameraFormat::kNv12:
      return GL_LUMINANCE;
    case CameraFormat::kMjpeg:
      break;
  }
  return GL_RGB;
}

const char* FragmentShader(const CameraFormat format) {
  switch (format) {
    case CameraFormat::kYuy2:
      return kYuy2Shader;
    case CameraFormat::kNv12:
      return kNv12Shader;
    case CameraFormat::kMjpeg:
      break;
  }
  return kRgbShader;
}

// A texture of |width| by |height| whose contents each picture replaces.
GLuint MakeTexture(const GLenum format, const int width, const int height) {
  GLuint texture = 0;
  glGenTextures(1, &texture);
  glBindTexture(GL_TEXTURE_2D, texture);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(format), width, height, 0,
               format, GL_UNSIGNED_BYTE, nullptr);
  glBindTexture(GL_TEXTURE_2D, 0);
  return texture;
}

GLuint Compile(const GLenum type, const char* source) {
  const GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok != GL_TRUE) {
    std::array<char, 512> log{};
    glGetShaderInfoLog(shader, log.size(), nullptr, log.data());
    ihs::log::error("[PreviewGl] a shader does not compile: {}", log.data());
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

}  // namespace

PreviewGl::PreviewGl(const CameraFormat format,
                     const int width,
                     const int height)
    : format_(format),
      width_(width),
      height_(height),
      source_width_(format == CameraFormat::kYuy2 ? (width + 1) / 2 : width) {}

bool PreviewGl::Make() {
  // The context is shared: what is pending is someone else's.
  while (glGetError() != GL_NO_ERROR) {
  }
  const GLuint vertex = Compile(GL_VERTEX_SHADER, kVertexShader);
  const GLuint fragment = Compile(GL_FRAGMENT_SHADER, FragmentShader(format_));
  if (vertex == 0 || fragment == 0) {
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    return false;
  }
  program_ = glCreateProgram();
  glAttachShader(program_, vertex);
  glAttachShader(program_, fragment);
  glBindAttribLocation(program_, kPositionAttribute, "a_position");
  glLinkProgram(program_);
  // Kept by the program.
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  GLint ok = GL_FALSE;
  glGetProgramiv(program_, GL_LINK_STATUS, &ok);
  if (ok != GL_TRUE) {
    std::array<char, 512> log{};
    glGetProgramInfoLog(program_, log.size(), nullptr, log.data());
    ihs::log::error("[PreviewGl] the program does not link: {}", log.data());
    return false;
  }
  source_size_location_ = glGetUniformLocation(program_, "u_source_size");
  chroma_size_location_ = glGetUniformLocation(program_, "u_chroma_size");
  chroma_green_location_ = glGetUniformLocation(program_, "u_chroma_green");
  glUseProgram(program_);
  glUniform1i(glGetUniformLocation(program_, "u_source"), 0);
  if (format_ == CameraFormat::kNv12) {
    glUniform1i(glGetUniformLocation(program_, "u_chroma"), 1);
  }
  glUseProgram(0);

  // Their storage is made once; each picture replaces their contents.
  source_ = MakeTexture(SourceFormat(format_), source_width_, height_);
  if (format_ == CameraFormat::kNv12) {
    chroma_ =
        MakeTexture(GL_LUMINANCE_ALPHA, (width_ + 1) / 2, (height_ + 1) / 2);
  }
  if (const GLenum error = glGetError(); error != GL_NO_ERROR) {
    ihs::log::error("[PreviewGl] the source texture cannot be made: 0x{:X}",
                    error);
    return false;
  }
  return true;
}

bool PreviewGl::Ready() {
  if (failed_) {
    return false;
  }
  if (!made_) {
    made_ = true;
    if (!Make()) {
      failed_ = true;
      Release();
      return false;
    }
  }
  return true;
}

bool PreviewGl::Draw(const uint8_t* pixels, const GLuint framebuffer) {
  if (!Ready()) {
    return false;
  }
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, source_);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, source_width_, height_,
                  SourceFormat(format_), GL_UNSIGNED_BYTE, pixels);
  if (format_ == CameraFormat::kNv12) {
    glBindTexture(GL_TEXTURE_2D, chroma_);
    glTexSubImage2D(
        GL_TEXTURE_2D, 0, 0, 0, (width_ + 1) / 2, (height_ + 1) / 2,
        GL_LUMINANCE_ALPHA, GL_UNSIGNED_BYTE,
        pixels + static_cast<size_t>(width_) * static_cast<size_t>(height_));
    glBindTexture(GL_TEXTURE_2D, 0);
  }
  DrawFrom(source_, chroma_, false, framebuffer);
  // Flutter's raster thread reads the texture from another context.
  glFlush();
  return true;
}

bool PreviewGl::CanImport() {
  static std::once_flag once;
  std::call_once(once, [] {
    create_image = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
        eglGetProcAddress("eglCreateImageKHR"));
    destroy_image = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
        eglGetProcAddress("eglDestroyImageKHR"));
    target_texture = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  });
  EGLDisplay display = eglGetCurrentDisplay();
  if (display == EGL_NO_DISPLAY || create_image == nullptr ||
      destroy_image == nullptr || target_texture == nullptr) {
    return false;
  }
  return HasExtension(eglQueryString(display, EGL_EXTENSIONS),
                      "EGL_EXT_image_dma_buf_import") &&
         HasExtension(reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS)),
                      "GL_OES_EGL_image");
}

bool PreviewGl::DrawDmaBuf(const DmaBuf& picture, const GLuint framebuffer) {
  if (format_ == CameraFormat::kMjpeg || !Ready()) {
    return false;
  }
  EGLDisplay display = eglGetCurrentDisplay();
  // Made for each picture: a buffer's fd can be another buffer's once the
  // stream's buffers are made again.
  std::array<EGLImageKHR, 2> images{EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR};
  bool ok = false;
  if (format_ == CameraFormat::kYuy2) {
    images[0] = Import(display, picture.fd, picture.offset, picture.stride,
                       kDrmFormatAbgr8888, source_width_, height_);
    ok = images[0] != EGL_NO_IMAGE_KHR && Bind(imported_, images[0]);
  } else {
    // Y as one channel, and U and V as two at half the size each way: the
    // shader converts them, as it does what is copied.
    images[0] = Import(display, picture.fd, picture.offset, picture.stride,
                       kDrmFormatR8, width_, height_);
    images[1] = Import(display, picture.chroma_fd, picture.chroma_offset,
                       picture.chroma_stride, kDrmFormatGr88, (width_ + 1) / 2,
                       (height_ + 1) / 2);
    ok = images[0] != EGL_NO_IMAGE_KHR && images[1] != EGL_NO_IMAGE_KHR &&
         Bind(imported_, images[0]) && Bind(imported_chroma_, images[1]);
  }
  if (ok) {
    DrawFrom(imported_, imported_chroma_, true, framebuffer);
    // The camera writes the buffer again once it is back.
    glFinish();
  }
  for (EGLImageKHR image : images) {
    if (image != EGL_NO_IMAGE_KHR) {
      destroy_image(display, image);
    }
  }
  return ok;
}

EGLImageKHR PreviewGl::Import(EGLDisplay display,
                              const int fd,
                              const uint32_t offset,
                              const int stride,
                              const EGLint fourcc,
                              const int width,
                              const int height) {
  // Linear: no modifier is given, and V4L2's buffers have none.
  const std::array<EGLint, 13> attributes = {EGL_WIDTH,
                                             width,
                                             EGL_HEIGHT,
                                             height,
                                             EGL_LINUX_DRM_FOURCC_EXT,
                                             fourcc,
                                             EGL_DMA_BUF_PLANE0_FD_EXT,
                                             fd,
                                             EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                                             static_cast<EGLint>(offset),
                                             EGL_DMA_BUF_PLANE0_PITCH_EXT,
                                             stride,
                                             EGL_NONE};
  EGLImageKHR image =
      create_image(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr,
                   attributes.data());
  if (image == EGL_NO_IMAGE_KHR) {
    // Not an error: the caller copies instead.  A GPU can want rows further
    // apart than a camera can give: radeonsi takes no pitch that is not a
    // multiple of 256 bytes, so 320x240 YUY2, 640 bytes a row, is refused.
    ihs::log::warn(
        "[PreviewGl] a dma-buf with rows {} bytes apart cannot be imported: "
        "0x{:X}",
        stride, eglGetError());
  }
  return image;
}

bool PreviewGl::Bind(GLuint& texture, EGLImageKHR image) {
  if (texture == 0) {
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  }
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, texture);
  // The context is shared: what is pending is someone else's.
  while (glGetError() != GL_NO_ERROR) {
  }
  target_texture(GL_TEXTURE_2D, image);
  const GLenum error = glGetError();
  glBindTexture(GL_TEXTURE_2D, 0);
  if (error != GL_NO_ERROR) {
    ihs::log::error("[PreviewGl] a dma-buf cannot be a texture: 0x{:X}", error);
    return false;
  }
  return true;
}

void PreviewGl::DrawFrom(const GLuint source,
                         const GLuint chroma,
                         const bool chroma_green,
                         const GLuint framebuffer) const {
  // The context is shared with other plugins: set what the draw depends on.
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, source);
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glViewport(0, 0, width_, height_);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  if (format_ == CameraFormat::kNv12) {
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, chroma);
    glActiveTexture(GL_TEXTURE0);
  }
  glUseProgram(program_);
  glUniform2f(source_size_location_, static_cast<GLfloat>(source_width_),
              static_cast<GLfloat>(height_));
  if (format_ == CameraFormat::kNv12) {
    // A texel for each two pixels, and one for an odd last pixel.
    const int chroma_width = (width_ + 1) / 2;
    const int chroma_height = (height_ + 1) / 2;
    glUniform2f(chroma_size_location_, static_cast<GLfloat>(chroma_width),
                static_cast<GLfloat>(chroma_height));
    glUniform1f(chroma_green_location_, chroma_green ? 1.0F : 0.0F);
  }
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glEnableVertexAttribArray(kPositionAttribute);
  glVertexAttribPointer(kPositionAttribute, 2, GL_FLOAT, GL_FALSE, 0,
                        kQuad.data());
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(kPositionAttribute);
  glUseProgram(0);
  if (format_ == CameraFormat::kNv12) {
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
  }
  glBindTexture(GL_TEXTURE_2D, 0);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void PreviewGl::Release() {
  if (program_ != 0) {
    glDeleteProgram(program_);
    program_ = 0;
  }
  if (source_ != 0) {
    glDeleteTextures(1, &source_);
    source_ = 0;
  }
  if (chroma_ != 0) {
    glDeleteTextures(1, &chroma_);
    chroma_ = 0;
  }
  if (imported_ != 0) {
    glDeleteTextures(1, &imported_);
    imported_ = 0;
  }
  if (imported_chroma_ != 0) {
    glDeleteTextures(1, &imported_chroma_);
    imported_chroma_ = 0;
  }
}
