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

// Gives a view made-up pictures, with a registrar in place of the shell's.

#include "camera/camera_view.h"

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <flutter/texture_registrar.h>
#include <gtest/gtest.h>

namespace camera_plugin {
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

class FakeRegistrar : public flutter::TextureRegistrar {
 public:
  explicit FakeRegistrar(const ShellContext& shell) : shell_(shell) {}

  int64_t RegisterTexture(flutter::TextureVariant* /* texture */) override {
    ++registered;
    return 7;
  }
  bool MarkTextureFrameAvailable(const int64_t texture_id) override {
    marked += texture_id == 7 ? 1 : 0;
    return true;
  }
  void UnregisterTexture(int64_t /* texture_id */,
                         const std::function<void()> callback) override {
    --registered;
    if (callback) {
      callback();
    }
  }
  bool UnregisterTexture(int64_t /* texture_id */) override {
    --registered;
    return true;
  }
  bool TextureMakeCurrent() override { return shell_.MakeCurrent(); }
  bool TextureClearCurrent() override { return shell_.ClearCurrent(); }

  int registered{0};
  int marked{0};

 private:
  const ShellContext& shell_;
};

// A camera that gives the pictures it is told to.
class TestView : public CameraView {
 public:
  using CameraView::Began;
  using CameraView::CameraView;
  using CameraView::Ended;
  using CameraView::ReportFailed;
  using CameraView::Show;

  [[nodiscard]] std::string camera_id() const override { return "test"; }
  bool Start() override {
    Began();
    return true;
  }
  void Stop() override { Ended(); }
  void PauseStream() const override {}
  void ResumeStream() const override {}
};

constexpr int kWidth = 64;
constexpr int kHeight = 48;

CameraMode Mode(const CameraFormat format) {
  return {format, {kWidth, kHeight}, CameraRate{30, 1}};
}

// Rows of |pad| bytes more than they need.
std::vector<uint8_t> Yuy2(const int pad = 0) {
  std::vector<uint8_t> bytes;
  for (int y = 0; y < kHeight; ++y) {
    for (int x = 0; x < kWidth; x += 2) {
      bytes.insert(bytes.end(), {180, 100, 180, 150});
    }
    bytes.insert(bytes.end(), static_cast<size_t>(pad), 0);
  }
  return bytes;
}

CameraPicture Picture(const std::vector<uint8_t>& bytes, const int stride) {
  CameraPicture picture;
  picture.first = {bytes.data(), bytes.size(), stride};
  picture.time = 42;
  return picture;
}

class CameraViewTest : public testing::Test {
 protected:
  static void SetUpTestSuite() {
    // Read once by GLib, when the first picture is saved.
    directory_ = std::filesystem::temp_directory_path() /
                 ("camera_view_test." + std::to_string(getpid()));
    std::filesystem::create_directories(directory_);
    std::ofstream(directory_ / "user-dirs.dirs")
        << "XDG_PICTURES_DIR=\"" << directory_.string() << "\"\n";
    setenv("XDG_CONFIG_HOME", directory_.c_str(), 1);
  }
  static void TearDownTestSuite() { std::filesystem::remove_all(directory_); }

  void SetUp() override {
    if (!shell_.usable()) {
      GTEST_SKIP() << "no OpenGL ES 2.0 context without a window";
    }
  }

  void Watch(TestView& view) {
    view.on_change = [this](const int run, const char* error) {
      changes_.emplace_back(run, error != nullptr ? error : "");
    };
    view.wants_image_frames = [] { return true; };
    view.on_image_frame = [this](CameraView::I420Frame frame) {
      frames_.push_back(std::move(frame));
    };
  }

  // The one gray-blue of Yuy2(), in every pixel.
  void ExpectTheFrame() {
    ASSERT_EQ(frames_.size(), 1U);
    const auto& frame = frames_.front();
    EXPECT_EQ(frame.width, kWidth);
    EXPECT_EQ(frame.height, kHeight);
    EXPECT_EQ(frame.time, 42);
    EXPECT_EQ(frame.y, std::vector<uint8_t>(kWidth * kHeight, 180));
    EXPECT_EQ(frame.u, std::vector<uint8_t>(kWidth * kHeight / 4, 100));
    EXPECT_EQ(frame.v, std::vector<uint8_t>(kWidth * kHeight / 4, 150));
  }

  inline static std::filesystem::path directory_;
  ShellContext shell_;
  FakeRegistrar registrar_{shell_};
  std::vector<std::pair<int, std::string>> changes_;
  std::vector<CameraView::I420Frame> frames_;
};

TEST_F(CameraViewTest, ShowsPicturesAndReportsTheFirst) {
  {
    TestView view(&registrar_, Mode(CameraFormat::kYuy2));
    EXPECT_EQ(view.texture_id(), 7);
    Watch(view);
    const int marked = registrar_.marked;
    view.Began();
    EXPECT_FALSE(view.showing());
    const auto bytes = Yuy2(16);
    view.Show(Picture(bytes, kWidth * 2 + 16));
    ExpectTheFrame();
    view.Show(Picture(bytes, kWidth * 2 + 16));
    EXPECT_TRUE(view.showing());
    EXPECT_EQ(registrar_.marked, marked + 2);
    EXPECT_EQ(changes_, (std::vector<std::pair<int, std::string>>{{1, ""}}));
    view.ReportFailed("unplugged");
    EXPECT_FALSE(view.showing());
    view.Ended();
    view.Began();
    view.Show(Picture(bytes, kWidth * 2 + 16));
    EXPECT_EQ(changes_, (std::vector<std::pair<int, std::string>>{
                            {1, ""}, {1, "unplugged"}, {2, ""}}));
    view.Ended();
  }
  EXPECT_EQ(registrar_.registered, 0);
}

TEST_F(CameraViewTest, TakesNv12InOnePlaneOrTwo) {
  const std::vector<uint8_t> y(kWidth * kHeight, 180);
  std::vector<uint8_t> uv;
  for (int i = 0; i < kWidth * kHeight / 4; ++i) {
    uv.insert(uv.end(), {100, 150});
  }
  TestView view(&registrar_, Mode(CameraFormat::kNv12));
  Watch(view);
  view.Began();
  CameraPicture picture = Picture(y, kWidth);
  picture.second = Plane{uv.data(), uv.size(), kWidth};
  view.Show(picture);
  ExpectTheFrame();
  frames_.clear();
  std::vector<uint8_t> both = y;
  both.insert(both.end(), uv.begin(), uv.end());
  view.Show(Picture(both, kWidth));
  ExpectTheFrame();
  view.Ended();
}

TEST_F(CameraViewTest, LeavesOutWhatIsNoPicture) {
  const std::vector<uint8_t> bytes(100, 0x55);
  for (const auto format :
       {CameraFormat::kYuy2, CameraFormat::kNv12, CameraFormat::kMjpeg}) {
    TestView view(&registrar_, Mode(format));
    Watch(view);
    const int marked = registrar_.marked;
    view.Began();
    view.Show(Picture(bytes, 0));
    EXPECT_EQ(registrar_.marked, marked);
    EXPECT_FALSE(view.showing());
    view.Ended();
  }
  EXPECT_TRUE(changes_.empty());
  EXPECT_TRUE(frames_.empty());
}

TEST_F(CameraViewTest, SavesAPictureOnlyWhileThereIsOne) {
  TestView view(&registrar_, Mode(CameraFormat::kYuy2));
  view.Began();
  EXPECT_FALSE(view.takePicture(0));
  const auto bytes = Yuy2();
  view.Show(Picture(bytes, 0));
  const auto path = view.takePicture(90);
  ASSERT_TRUE(path);
  EXPECT_EQ(std::filesystem::path(*path).parent_path(), directory_);
  EXPECT_GT(std::filesystem::file_size(*path), 100U);
  view.Ended();
  EXPECT_FALSE(view.takePicture(0));
}

}  // namespace
}  // namespace camera_plugin
