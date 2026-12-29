// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#include "gl/gl_context.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <thread>
#include <vector>

#include <flutter/texture_registrar.h>
#include <gtest/gtest.h>

namespace plugin_common {
namespace {

// A display without windows and a context on it, as the shell's texture
// context.
class ShellContext {
 public:
  ShellContext() {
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
    const EGLint config_attributes[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                                        EGL_SURFACE_TYPE, 0, EGL_NONE};
    EGLint count = 0;
    if (eglChooseConfig(display_, config_attributes, &config_, 1, &count) !=
            EGL_TRUE ||
        count == 0) {
      return;
    }
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 2,
                                         EGL_NONE};
    context_ =
        eglCreateContext(display_, config_, EGL_NO_CONTEXT, context_attributes);
  }

  ~ShellContext() {
    if (display_ != EGL_NO_DISPLAY) {
      eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      if (context_ != EGL_NO_CONTEXT) {
        eglDestroyContext(display_, context_);
      }
      eglTerminate(display_);
    }
  }

  ShellContext(const ShellContext&) = delete;
  ShellContext& operator=(const ShellContext&) = delete;

  [[nodiscard]] bool usable() const { return context_ != EGL_NO_CONTEXT; }
  [[nodiscard]] ShellEgl egl() const { return {display_, config_, context_}; }
  [[nodiscard]] bool MakeCurrent() const {
    return eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE, context_) ==
           EGL_TRUE;
  }
  [[nodiscard]] bool ClearCurrent() const {
    return eglMakeCurrent(display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                          EGL_NO_CONTEXT) == EGL_TRUE;
  }

 private:
  EGLDisplay display_{EGL_NO_DISPLAY};
  EGLConfig config_{};
  EGLContext context_{EGL_NO_CONTEXT};
};

// The shell's registrar, as far as a context uses it.
class FakeRegistrar : public flutter::TextureRegistrar {
 public:
  explicit FakeRegistrar(const ShellContext& shell) : shell_(shell) {}

  int64_t RegisterTexture(flutter::TextureVariant* /* texture */) override {
    return -1;
  }
  bool MarkTextureFrameAvailable(int64_t /* texture_id */) override {
    return false;
  }
  void UnregisterTexture(int64_t /* texture_id */,
                         std::function<void()> /* callback */) override {}
  bool UnregisterTexture(int64_t /* texture_id */) override { return false; }
  bool TextureMakeCurrent() override {
    ++made_current;
    return shell_.MakeCurrent();
  }
  bool TextureClearCurrent() override { return shell_.ClearCurrent(); }
  bool TextureBeginWork() override {
    if (!allow_work) {
      return false;
    }
    ++open_work;
    return true;
  }
  void TextureEndWork() override { --open_work; }

  std::atomic<bool> allow_work{true};
  std::atomic<int> open_work{0};
  std::atomic<int> made_current{0};

 private:
  const ShellContext& shell_;
};

constexpr char kForce[] = "GL_CONTEXT_TEST_SHARED";

class GlContextTest : public testing::Test {
 protected:
  void SetUp() override {
    unsetenv("GL_CONTEXT_TEST_SHARED");
    if (!shell_.usable()) {
      GTEST_SKIP() << "no OpenGL ES 2.0 context without a window";
    }
  }

  ShellContext shell_;
  FakeRegistrar registrar_{shell_};
};

// Fills a 4x4 texture with |red| through a framebuffer and reads it back.
GLubyte DrawAndRead(const GLubyte red, GLuint* texture) {
  glGenTextures(1, texture);
  glBindTexture(GL_TEXTURE_2D, *texture);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE,
               nullptr);
  GLuint framebuffer = 0;
  glGenFramebuffers(1, &framebuffer);
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         *texture, 0);
  glClearColor(static_cast<float>(red) / 255.0f, 0, 0, 1);
  glClear(GL_COLOR_BUFFER_BIT);
  std::array<GLubyte, 4> pixel{};
  glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glDeleteFramebuffers(1, &framebuffer);
  glFinish();
  return pixel[0];
}

TEST_F(GlContextTest, OwnContextSharesTexturesWithTheShell) {
  GlContext context(&registrar_, shell_.egl(), kForce);
  ASSERT_TRUE(context.own()) << context.shared_reason();
  GLuint texture = 0;
  {
    const GlContext::Scope scope(context);
    ASSERT_TRUE(scope.current());
    EXPECT_NE(eglGetCurrentContext(), shell_.egl().share_context);
    EXPECT_EQ(DrawAndRead(200, &texture), 200);
    EXPECT_EQ(registrar_.open_work, 1);
  }
  EXPECT_EQ(eglGetCurrentContext(), EGL_NO_CONTEXT);
  EXPECT_EQ(registrar_.open_work, 0);
  EXPECT_EQ(registrar_.made_current, 0);
  // The shell's context sees the texture.
  ASSERT_TRUE(shell_.MakeCurrent());
  EXPECT_EQ(glIsTexture(texture), GL_TRUE);
  glDeleteTextures(1, &texture);
  EXPECT_TRUE(shell_.ClearCurrent());
  context.Destroy();
  EXPECT_EQ(registrar_.open_work, 0);
  const GlContext::Scope after(context);
  EXPECT_FALSE(after.current());
}

TEST_F(GlContextTest, TakesTheShellsWithoutHandles) {
  GlContext context(&registrar_, std::nullopt, kForce);
  EXPECT_FALSE(context.own());
  EXPECT_EQ(context.shared_reason(), "the shell gives no EGL context");
  {
    const GlContext::Scope scope(context);
    EXPECT_TRUE(scope.current());
    EXPECT_EQ(eglGetCurrentContext(), shell_.egl().share_context);
  }
  EXPECT_EQ(registrar_.made_current, 1);
  EXPECT_EQ(eglGetCurrentContext(), EGL_NO_CONTEXT);
}

TEST_F(GlContextTest, TakesTheShellsWhenWorkCannotBeWaitedFor) {
  registrar_.allow_work = false;
  const GlContext context(&registrar_, shell_.egl(), kForce);
  EXPECT_FALSE(context.own());
  EXPECT_EQ(context.shared_reason(), "the shell cannot wait for the work");
}

TEST_F(GlContextTest, TakesTheShellsWhenAskedTo) {
  setenv("GL_CONTEXT_TEST_SHARED", "1", 1);
  const GlContext context(&registrar_, shell_.egl(), kForce);
  unsetenv("GL_CONTEXT_TEST_SHARED");
  EXPECT_FALSE(context.own());
  EXPECT_EQ(context.shared_reason(), "GL_CONTEXT_TEST_SHARED=1");
}

TEST_F(GlContextTest, StopsOnceTheShellShutsDown) {
  GlContext context(&registrar_, shell_.egl(), kForce);
  ASSERT_TRUE(context.own());
  registrar_.allow_work = false;
  {
    const GlContext::Scope scope(context);
    EXPECT_FALSE(scope.current());
  }
  // Not asked again: the registrar may be gone.
  registrar_.allow_work = true;
  {
    const GlContext::Scope scope(context);
    EXPECT_FALSE(scope.current());
  }
  context.Destroy();
  EXPECT_EQ(registrar_.open_work, 0);
  EXPECT_EQ(registrar_.made_current, 0);
}

TEST_F(GlContextTest, OwnersDrawAtOnce) {
  constexpr int kOwners = 4;
  constexpr int kFrames = 200;
  std::vector<std::unique_ptr<GlContext>> contexts;
  for (int i = 0; i < kOwners; ++i) {
    contexts.push_back(
        std::make_unique<GlContext>(&registrar_, shell_.egl(), kForce));
    ASSERT_TRUE(contexts.back()->own());
  }
  std::atomic<int> wrong{0};
  std::atomic<int> not_current{0};
  std::vector<std::thread> threads;
  threads.reserve(kOwners);
  for (int i = 0; i < kOwners; ++i) {
    threads.emplace_back([&, i] {
      const auto red = static_cast<GLubyte>(40 + i * 50);
      for (int frame = 0; frame < kFrames; ++frame) {
        const GlContext::Scope scope(*contexts[static_cast<size_t>(i)]);
        if (!scope.current()) {
          ++not_current;
          continue;
        }
        GLuint texture = 0;
        if (DrawAndRead(red, &texture) != red) {
          ++wrong;
        }
        glDeleteTextures(1, &texture);
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(wrong, 0);
  EXPECT_EQ(not_current, 0);
  EXPECT_EQ(registrar_.made_current, 0);
  for (auto& context : contexts) {
    context->Destroy();
  }
  EXPECT_EQ(registrar_.open_work, 0);
}

}  // namespace
}  // namespace plugin_common
