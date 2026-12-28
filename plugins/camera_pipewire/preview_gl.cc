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

#include "logging/logging.h"

namespace {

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
  const GLuint fragment =
      Compile(GL_FRAGMENT_SHADER,
              format_ == CameraFormat::kYuy2 ? kYuy2Shader : kRgbShader);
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
  glUseProgram(program_);
  glUniform1i(glGetUniformLocation(program_, "u_source"), 0);
  glUseProgram(0);

  // Its storage is made once; each picture replaces its contents.
  const GLenum source_format =
      format_ == CameraFormat::kYuy2 ? GL_RGBA : GL_RGB;
  glGenTextures(1, &source_);
  glBindTexture(GL_TEXTURE_2D, source_);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(source_format),
               source_width_, height_, 0, source_format, GL_UNSIGNED_BYTE,
               nullptr);
  glBindTexture(GL_TEXTURE_2D, 0);
  if (const GLenum error = glGetError(); error != GL_NO_ERROR) {
    ihs::log::error("[PreviewGl] the source texture cannot be made: 0x{:X}",
                    error);
    return false;
  }
  return true;
}

bool PreviewGl::Draw(const uint8_t* pixels, const GLuint framebuffer) {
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

  const GLenum source_format =
      format_ == CameraFormat::kYuy2 ? GL_RGBA : GL_RGB;
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, source_);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, source_width_, height_, source_format,
                  GL_UNSIGNED_BYTE, pixels);

  // The context is shared with other plugins: set what the draw depends on.
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glViewport(0, 0, width_, height_);
  glDisable(GL_BLEND);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_STENCIL_TEST);
  glDisable(GL_CULL_FACE);
  glUseProgram(program_);
  glUniform2f(source_size_location_, static_cast<GLfloat>(source_width_),
              static_cast<GLfloat>(height_));
  glBindBuffer(GL_ARRAY_BUFFER, 0);
  glEnableVertexAttribArray(kPositionAttribute);
  glVertexAttribPointer(kPositionAttribute, 2, GL_FLOAT, GL_FALSE, 0,
                        kQuad.data());
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glDisableVertexAttribArray(kPositionAttribute);
  glUseProgram(0);
  glBindTexture(GL_TEXTURE_2D, 0);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  // Flutter's raster thread reads the texture from another context.
  glFlush();
  return true;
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
}
