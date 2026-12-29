// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <EGL/egl.h>

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace flutter {
class TextureRegistrar;
}

namespace plugin_common {

// What the shell gives a plugin to make a context of its own with
// (FlutterDesktopPluginRegistrarGetEglContext).
struct ShellEgl {
  EGLDisplay display;
  EGLConfig config;
  EGLContext share_context;
};

// The GL context a plugin draws with, one for each player, camera or the like.
// Where the shell allows it, a context of its own that shares objects with the
// shell's texture context: then each draws on its own thread, and none waits
// for another or for other plugins.  Otherwise the shell's texture context,
// taken by one at a time across every plugin that uses this class.
//
// Framebuffers and vertex arrays are not shared between contexts, so the owner
// makes, uses and deletes them all in its own.  Textures are shared.
class GlContext {
 public:
  // On the platform thread.  |shell| is empty when the shell gives no EGL
  // handles.  The environment variable |force_shared|, set to 1, takes the
  // shell's context anyway.
  GlContext(flutter::TextureRegistrar* textures,
            const std::optional<ShellEgl>& shell,
            std::string_view force_shared);

  // Leaves a context of its own that Destroy did not delete: the registrar may
  // be gone by now.
  ~GlContext() = default;

  GlContext(const GlContext&) = delete;
  GlContext& operator=(const GlContext&) = delete;

  // Whether the context is its own.
  [[nodiscard]] bool own() const { return own_; }
  // Why the shell's context is used; empty for one of its own.
  [[nodiscard]] const std::string& shared_reason() const {
    return shared_reason_;
  }

  // Deletes a context of its own, once the caller has deleted its GL objects
  // in a Scope.  Skipped once the shell has begun shutting down: the context
  // goes with the display.  No Scope is current afterwards.
  void Destroy();

  // Makes the context current on this thread for its lifetime, if current()
  // says so.  It is not current once the shell has begun shutting down.
  class Scope {
   public:
    explicit Scope(GlContext& context);
    ~Scope();

    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    [[nodiscard]] bool current() const { return current_; }

   private:
    GlContext& context_;
    std::unique_lock<std::mutex> lock_;
    bool current_{false};
    // Inside TextureBeginWork/EndWork.
    bool working_{false};
  };

 private:
  // Brackets work on a context of its own.  False from the first refusal on:
  // the shell is shutting down, and its registrar is freed soon after.
  bool BeginWork();
  void EndWork();

  flutter::TextureRegistrar* textures_;
  bool own_{false};
  std::string shared_reason_;
  EGLDisplay display_{EGL_NO_DISPLAY};
  // Under mutex_.
  EGLContext context_{EGL_NO_CONTEXT};
  // A context is current on one thread at a time: its own lock.
  std::mutex mutex_;
  std::atomic<bool> stopped_{false};
};

}  // namespace plugin_common
