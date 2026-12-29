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

// Draws pictures with PreviewGl into a framebuffer of an OpenGL ES 2.0 context
// without a window, reads them back and checks them against a conversion on
// the CPU.  Skipped without an EGL display that offers such a context; the
// dma-buf tests also without dma-buf import, or without /dev/udmabuf.

#include "preview_gl.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include <fcntl.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <gtest/gtest.h>

namespace {

class Context {
 public:
  Context() {
    const char* extensions = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
    if (extensions != nullptr &&
        std::strstr(extensions, "EGL_MESA_platform_surfaceless") != nullptr) {
      display_ = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
                                       EGL_DEFAULT_DISPLAY, nullptr);
    }
    if (display_ == EGL_NO_DISPLAY) {
      display_ = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    if (display_ == EGL_NO_DISPLAY ||
        eglInitialize(display_, nullptr, nullptr) != EGL_TRUE) {
      display_ = EGL_NO_DISPLAY;
      return;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    // Any surface type: it draws to a framebuffer, and a display without
    // windows has no configs for them.
    const EGLint config_attributes[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                        EGL_SURFACE_TYPE, 0, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint count = 0;
    if (eglChooseConfig(display_, config_attributes, &config, 1, &count) !=
            EGL_TRUE ||
        count == 0) {
      return;
    }
    // ES 2.0, as the shell may give the plugin.
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2,
                                         EGL_NONE};
    context_ =
        eglCreateContext(display_, config, EGL_NO_CONTEXT, context_attributes);
    if (context_ != EGL_NO_CONTEXT &&
        eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) !=
            EGL_TRUE) {
      eglDestroyContext(display_, context_);
      context_ = EGL_NO_CONTEXT;
    }
  }
  ~Context() {
    if (context_ != EGL_NO_CONTEXT) {
      eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      eglDestroyContext(display_, context_);
    }
    if (display_ != EGL_NO_DISPLAY) {
      eglTerminate(display_);
    }
  }
  Context(const Context&) = delete;
  Context& operator=(const Context&) = delete;
  [[nodiscard]] bool ok() const { return context_ != EGL_NO_CONTEXT; }

 private:
  EGLDisplay display_{EGL_NO_DISPLAY};
  EGLContext context_{EGL_NO_CONTEXT};
};

// An RGBA texture as the plugin gives Flutter, and a framebuffer to draw it.
class Target {
 public:
  Target(const int width, const int height) : width_(width), height_(height) {
    glGenTextures(1, &texture_);
    glBindTexture(GL_TEXTURE_2D, texture_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &framebuffer_);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           texture_, 0);
    complete_ =
        glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  ~Target() {
    glDeleteFramebuffers(1, &framebuffer_);
    glDeleteTextures(1, &texture_);
  }
  Target(const Target&) = delete;
  Target& operator=(const Target&) = delete;
  [[nodiscard]] bool complete() const { return complete_; }
  [[nodiscard]] GLuint framebuffer() const { return framebuffer_; }
  // Row 0 first, as the texture holds them.
  [[nodiscard]] std::vector<uint8_t> Read() const {
    std::vector<uint8_t> rgba(static_cast<size_t>(width_) * height_ * 4);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, width_, height_, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return rgba;
  }

 private:
  int width_;
  int height_;
  GLuint texture_{};
  GLuint framebuffer_{};
  bool complete_{false};
};

// BT.601, limited range, as decode_yuy2 does it.
void Reference(const int y, const int u, const int v, int* rgb) {
  const int c = y - 16;
  const int d = u - 128;
  const int e = v - 128;
  rgb[0] = std::clamp((298 * c + 409 * e + 128) >> 8, 0, 255);
  rgb[1] = std::clamp((298 * c - 100 * d - 208 * e + 128) >> 8, 0, 255);
  rgb[2] = std::clamp((298 * c + 516 * d + 128) >> 8, 0, 255);
}

// The GPU's arithmetic is not the CPU's integer one.
constexpr int kTolerance = 3;

// Not a power of two, and every pixel of a pair different from the other.
constexpr int kWidth = 102;
constexpr int kHeight = 37;

// Where byte |column| of row |row| is, in rows of |stride| bytes.
size_t Offset(const int row, const int stride, const int column) {
  return static_cast<size_t>(row) * static_cast<size_t>(stride) +
         static_cast<size_t>(column);
}

// A YUY2 picture of rows of |stride| bytes; |seed| makes another.
std::vector<uint8_t> Yuy2(const int stride, const int seed) {
  std::vector<uint8_t> yuy2(Offset(kHeight, stride, 0));
  for (int row = 0; row < kHeight; ++row) {
    for (int x = 0; x < kWidth; x += 2) {
      uint8_t* p = &yuy2[Offset(row, stride, x * 2)];
      const int r = row + seed;
      p[0] = static_cast<uint8_t>(16 + (x * 7 + r * 3) % 220);   // Y0
      p[1] = static_cast<uint8_t>((x * 5 + r * 11) % 256);       // U
      p[2] = static_cast<uint8_t>(235 - (x * 3 + r * 5) % 220);  // Y1
      p[3] = static_cast<uint8_t>((x * 13 + r * 2) % 256);       // V
    }
  }
  return yuy2;
}

// The furthest a channel of |rgba| is from the CPU's conversion of |yuy2|.
// -1 if an alpha is not 255.
int Worst(const std::vector<uint8_t>& yuy2,
          const int stride,
          const std::vector<uint8_t>& rgba) {
  int worst = 0;
  for (int row = 0; row < kHeight; ++row) {
    for (int x = 0; x < kWidth; ++x) {
      const uint8_t* p = &yuy2[Offset(row, stride, (x & ~1) * 2)];
      int want[3];
      Reference(p[(x & 1) != 0 ? 2 : 0], p[1], p[3], want);
      const uint8_t* got = &rgba[Offset(row, kWidth * 4, x * 4)];
      for (int i = 0; i < 3; ++i) {
        worst = std::max(worst, std::abs(got[i] - want[i]));
      }
      if (got[3] != 255) {
        return -1;
      }
    }
  }
  return worst;
}

// A dma-buf of system memory, as V4L2's are, mapped for writing.
class DmaBuf {
 public:
  explicit DmaBuf(const size_t size) {
    const auto page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    size_ = (size + page - 1) / page * page;
    const int device = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (device < 0) {
      return;
    }
    memfd_ = memfd_create("preview_gl_test", MFD_ALLOW_SEALING | MFD_CLOEXEC);
    if (memfd_ >= 0 && ftruncate(memfd_, static_cast<off_t>(size_)) == 0 &&
        fcntl(memfd_, F_ADD_SEALS, F_SEAL_SHRINK) == 0) {
      udmabuf_create create{};
      create.memfd = static_cast<__u32>(memfd_);
      create.flags = UDMABUF_FLAGS_CLOEXEC;
      create.offset = 0;
      create.size = size_;
      fd_ = ioctl(device, UDMABUF_CREATE, &create);
    }
    close(device);
    if (fd_ >= 0) {
      void* data =
          mmap(nullptr, size_, PROT_READ | PROT_WRITE, MAP_SHARED, memfd_, 0);
      data_ = data != MAP_FAILED ? static_cast<uint8_t*>(data) : nullptr;
    }
  }
  ~DmaBuf() {
    if (data_ != nullptr) {
      munmap(data_, size_);
    }
    if (fd_ >= 0) {
      close(fd_);
    }
    if (memfd_ >= 0) {
      close(memfd_);
    }
  }
  DmaBuf(const DmaBuf&) = delete;
  DmaBuf& operator=(const DmaBuf&) = delete;

  [[nodiscard]] bool ok() const { return data_ != nullptr; }
  [[nodiscard]] int fd() const { return fd_; }
  [[nodiscard]] uint8_t* data() const { return data_; }

 private:
  size_t size_{};
  int memfd_{-1};
  int fd_{-1};
  uint8_t* data_{};
};

TEST(PreviewGl, ConvertsYuy2) {
  const Context context;
  if (!context.ok()) {
    GTEST_SKIP() << "no OpenGL ES 2.0 context without a window";
  }
  const auto yuy2 = Yuy2(kWidth * 2, 0);
  // What was tested: it differs from one board to the next.
  std::cout << "GL_RENDERER: "
            << reinterpret_cast<const char*>(glGetString(GL_RENDERER)) << "\n";
  const Target target(kWidth, kHeight);
  ASSERT_TRUE(target.complete());
  PreviewGl preview(CameraFormat::kYuy2, kWidth, kHeight);
  // A second picture over the first: the storage is kept.
  ASSERT_TRUE(preview.Draw(yuy2.data(), target.framebuffer()));
  ASSERT_TRUE(preview.Draw(yuy2.data(), target.framebuffer()));
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
  const int worst = Worst(yuy2, kWidth * 2, target.Read());
  EXPECT_GE(worst, 0) << "an alpha is not 255";
  EXPECT_LE(worst, kTolerance);
  preview.Release();
}

TEST(PreviewGl, DrawsYuy2FromDmaBuf) {
  const Context context;
  if (!context.ok()) {
    GTEST_SKIP() << "no OpenGL ES 2.0 context without a window";
  }
  if (!PreviewGl::CanImport()) {
    GTEST_SKIP() << "no dma-buf import";
  }
  // Rows padded past their 204 bytes, as a camera may.
  constexpr int kStride = 256;
  const DmaBuf buffer(static_cast<size_t>(kStride) * kHeight);
  if (!buffer.ok()) {
    GTEST_SKIP() << "no /dev/udmabuf to make a dma-buf with";
  }
  const Target target(kWidth, kHeight);
  ASSERT_TRUE(target.complete());
  PreviewGl preview(CameraFormat::kYuy2, kWidth, kHeight);
  // The buffer is written again between the pictures, as the camera does: the
  // second shows what it holds then.
  for (const int seed : {0, 17}) {
    const auto yuy2 = Yuy2(kStride, seed);
    std::memcpy(buffer.data(), yuy2.data(), yuy2.size());
    ASSERT_TRUE(
        preview.DrawDmaBuf({buffer.fd(), 0, kStride}, target.framebuffer()));
    ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    const int worst = Worst(yuy2, kStride, target.Read());
    EXPECT_GE(worst, 0) << "an alpha is not 255, picture " << seed;
    EXPECT_LE(worst, kTolerance) << "picture " << seed;
  }
  preview.Release();
}

TEST(PreviewGl, RefusesDmaBufItCannotImport) {
  const Context context;
  if (!context.ok() || !PreviewGl::CanImport()) {
    GTEST_SKIP() << "no dma-buf import";
  }
  const Target target(kWidth, kHeight);
  ASSERT_TRUE(target.complete());
  PreviewGl preview(CameraFormat::kYuy2, kWidth, kHeight);
  // Not a dma-buf: the caller copies the picture instead.
  EXPECT_FALSE(preview.DrawDmaBuf({-1, 0, kWidth * 2}, target.framebuffer()));
  const auto yuy2 = Yuy2(kWidth * 2, 0);
  EXPECT_TRUE(preview.Draw(yuy2.data(), target.framebuffer()));
  EXPECT_LE(Worst(yuy2, kWidth * 2, target.Read()), kTolerance);
  preview.Release();
}

// An NV12 picture as the stream keeps it, without padding: |width| by
// |height| bytes of Y, then rows of (width + 1) / 2 pairs of U and V.
std::vector<uint8_t> Nv12(const int width, const int height) {
  const int pairs = (width + 1) / 2;
  const int chroma_rows = (height + 1) / 2;
  const size_t y_bytes =
      static_cast<size_t>(width) * static_cast<size_t>(height);
  std::vector<uint8_t> nv12(y_bytes + static_cast<size_t>(pairs) * 2 *
                                          static_cast<size_t>(chroma_rows));
  for (int row = 0; row < height; ++row) {
    for (int x = 0; x < width; ++x) {
      nv12[Offset(row, width, x)] =
          static_cast<uint8_t>(16 + (x * 7 + row * 3) % 220);
    }
  }
  uint8_t* uv = nv12.data() + y_bytes;
  for (int row = 0; row < chroma_rows; ++row) {
    for (int i = 0; i < pairs; ++i) {
      uv[Offset(row, pairs * 2, i * 2)] =
          static_cast<uint8_t>((i * 5 + row * 11) % 256);
      uv[Offset(row, pairs * 2, i * 2 + 1)] =
          static_cast<uint8_t>((i * 13 + row * 2) % 256);
    }
  }
  return nv12;
}

TEST(PreviewGl, ConvertsNv12) {
  const Context context;
  if (!context.ok()) {
    GTEST_SKIP() << "no OpenGL ES 2.0 context without a window";
  }
  // Odd both ways: the last column and row have a U and V of their own.
  constexpr int kWidth = 101;
  constexpr int kHeight = 37;
  const auto nv12 = Nv12(kWidth, kHeight);
  const Target target(kWidth, kHeight);
  ASSERT_TRUE(target.complete());
  PreviewGl preview(CameraFormat::kNv12, kWidth, kHeight);
  ASSERT_TRUE(preview.Draw(nv12.data(), target.framebuffer()));
  ASSERT_TRUE(preview.Draw(nv12.data(), target.framebuffer()));
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
  const auto rgba = target.Read();
  const uint8_t* uv = nv12.data() + static_cast<size_t>(kWidth) * kHeight;
  const int pairs = (kWidth + 1) / 2;
  int worst = 0;
  for (int row = 0; row < kHeight; ++row) {
    for (int x = 0; x < kWidth; ++x) {
      const uint8_t* c = &uv[Offset(row / 2, pairs * 2, (x / 2) * 2)];
      int want[3];
      Reference(nv12[Offset(row, kWidth, x)], c[0], c[1], want);
      const uint8_t* got = &rgba[Offset(row, kWidth * 4, x * 4)];
      for (int i = 0; i < 3; ++i) {
        worst = std::max(worst, std::abs(got[i] - want[i]));
      }
      ASSERT_EQ(got[3], 255) << "row " << row << ", column " << x;
    }
  }
  EXPECT_LE(worst, kTolerance);
  preview.Release();
}

TEST(PreviewGl, DrawsNv12FromDmaBuf) {
  const Context context;
  if (!context.ok()) {
    GTEST_SKIP() << "no OpenGL ES 2.0 context without a window";
  }
  if (!PreviewGl::CanImport()) {
    GTEST_SKIP() << "no dma-buf import";
  }
  constexpr int kWidth = 101;
  constexpr int kHeight = 37;
  constexpr int kChromaRows = (kHeight + 1) / 2;
  constexpr int kChromaRow = (kWidth + 1) / 2 * 2;
  // Rows padded to 256 bytes, which every GPU takes as a pitch.
  constexpr int kStride = 256;
  const auto nv12 = Nv12(kWidth, kHeight);
  const uint8_t* uv = nv12.data() + static_cast<size_t>(kWidth) * kHeight;
  // The UV rows after the Y rows, as V4L2 gives them.
  const DmaBuf one(static_cast<size_t>(kStride) * (kHeight + kChromaRows));
  // And in a buffer of their own.
  const DmaBuf y_plane(static_cast<size_t>(kStride) * kHeight);
  const DmaBuf uv_plane(static_cast<size_t>(kStride) * kChromaRows);
  if (!one.ok() || !y_plane.ok() || !uv_plane.ok()) {
    GTEST_SKIP() << "no /dev/udmabuf to make a dma-buf with";
  }
  for (int row = 0; row < kHeight; ++row) {
    std::memcpy(one.data() + Offset(row, kStride, 0),
                nv12.data() + Offset(row, kWidth, 0), kWidth);
    std::memcpy(y_plane.data() + Offset(row, kStride, 0),
                nv12.data() + Offset(row, kWidth, 0), kWidth);
  }
  for (int row = 0; row < kChromaRows; ++row) {
    std::memcpy(one.data() + Offset(kHeight + row, kStride, 0),
                uv + Offset(row, kChromaRow, 0), kChromaRow);
    std::memcpy(uv_plane.data() + Offset(row, kStride, 0),
                uv + Offset(row, kChromaRow, 0), kChromaRow);
  }
  const Target target(kWidth, kHeight);
  ASSERT_TRUE(target.complete());
  PreviewGl preview(CameraFormat::kNv12, kWidth, kHeight);
  const auto check = [&](const char* what) {
    const auto rgba = target.Read();
    int worst = 0;
    for (int row = 0; row < kHeight; ++row) {
      for (int x = 0; x < kWidth; ++x) {
        const uint8_t* c = &uv[Offset(row / 2, kChromaRow, (x / 2) * 2)];
        int want[3];
        Reference(nv12[Offset(row, kWidth, x)], c[0], c[1], want);
        const uint8_t* got = &rgba[Offset(row, kWidth * 4, x * 4)];
        for (int i = 0; i < 3; ++i) {
          worst = std::max(worst, std::abs(got[i] - want[i]));
        }
      }
    }
    EXPECT_LE(worst, kTolerance) << what;
  };

  PreviewGl::DmaBuf in_one{one.fd(), 0, kStride};
  in_one.chroma_fd = one.fd();
  in_one.chroma_offset = static_cast<uint32_t>(kStride * kHeight);
  in_one.chroma_stride = kStride;
  ASSERT_TRUE(preview.DrawDmaBuf(in_one, target.framebuffer()));
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
  check("in one buffer");

  // Something else first, so that the second draw is seen to replace it.
  ASSERT_TRUE(preview.Draw(std::vector<uint8_t>(nv12.size(), 16).data(),
                           target.framebuffer()));
  PreviewGl::DmaBuf in_two{y_plane.fd(), 0, kStride};
  in_two.chroma_fd = uv_plane.fd();
  in_two.chroma_offset = 0;
  in_two.chroma_stride = kStride;
  ASSERT_TRUE(preview.DrawDmaBuf(in_two, target.framebuffer()));
  check("in two buffers");

  // And copied again after: V back in alpha.
  ASSERT_TRUE(preview.Draw(nv12.data(), target.framebuffer()));
  check("copied after");
  preview.Release();
}

TEST(PreviewGl, CopiesRgb) {
  const Context context;
  if (!context.ok()) {
    GTEST_SKIP() << "no OpenGL ES 2.0 context without a window";
  }
  constexpr int kWidth = 63;
  constexpr int kHeight = 21;
  std::vector<uint8_t> rgb(static_cast<size_t>(kWidth) * kHeight * 3);
  for (size_t i = 0; i < rgb.size(); ++i) {
    rgb[i] = static_cast<uint8_t>((i * 37) % 256);
  }
  const Target target(kWidth, kHeight);
  ASSERT_TRUE(target.complete());
  PreviewGl preview(CameraFormat::kMjpeg, kWidth, kHeight);
  ASSERT_TRUE(preview.Draw(rgb.data(), target.framebuffer()));
  ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
  const auto rgba = target.Read();
  for (size_t p = 0; p < static_cast<size_t>(kWidth) * kHeight; ++p) {
    for (int i = 0; i < 3; ++i) {
      ASSERT_EQ(rgba[p * 4 + i], rgb[p * 3 + i]) << "pixel " << p;
    }
  }
  preview.Release();
}

}  // namespace
