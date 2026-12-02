/*
 * Copyright 2020-2023 Toyota Connected North America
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

#include "url_launcher_plugin.h"

#include "messages.g.h"

#include <flutter/plugin_registrar.h>

#include <memory>
#include <sstream>
#include <string>

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace url_launcher_linux {

// static
void UrlLauncherPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrar* registrar) {
  auto plugin = std::make_unique<UrlLauncherPlugin>();

  SetUp(registrar->messenger(), plugin.get());

  registrar->AddPlugin(std::move(plugin));
}

UrlLauncherPlugin::UrlLauncherPlugin() = default;

UrlLauncherPlugin::~UrlLauncherPlugin() = default;

namespace {

constexpr char kXdgOpen[] = "/usr/bin/xdg-open";
constexpr auto kLaunchWait = std::chrono::seconds(2);
constexpr auto kPollInterval = std::chrono::milliseconds(10);

// Schemes that may be handed to xdg-open. Shared by CanLaunchUrl and
// LaunchUrl so the launch path cannot bypass the check.
bool HasAllowedScheme(const std::string& url) {
  if (url.find(':') == std::string::npos) {
    return false;
  }

#if defined(URL_LAUNCHER_ALLOW_FILE)
  // Opt-in at build time (URL_LAUNCHER_ALLOW_FILE); see CMakeLists.txt.
  if (url.rfind("file:", 0) == 0) {
    return true;
  }
#endif
  return url.rfind("https:", 0) == 0 || url.rfind("http:", 0) == 0 ||
         url.rfind("ftp:", 0) == 0 || url.rfind("mailto:", 0) == 0 ||
         url.rfind("tel:", 0) == 0;
}

}  // namespace

ErrorOr<bool> UrlLauncherPlugin::CanLaunchUrl(const std::string& url) {
  return HasAllowedScheme(url);
}

ErrorOr<std::optional<std::string>> UrlLauncherPlugin::LaunchUrl(
    const std::string& url) {
  if (!HasAllowedScheme(url)) {
    return FlutterError("invalid_url", "URL scheme is not permitted: " + url);
  }

  // posix_spawn rather than fork + execl: nothing runs in a forked copy of
  // this multithreaded process, and a failed spawn comes back as an error.
  std::string arg0 = "xdg-open";
  std::string arg1 = url;
  char* const argv[] = {arg0.data(), arg1.data(), nullptr};
  pid_t pid = -1;
  if (const int err =
          posix_spawn(&pid, kXdgOpen, nullptr, nullptr, argv, environ);
      err != 0) {
    return FlutterError("open_error", std::string("Failed to start ") +
                                          kXdgOpen + ": " + std::strerror(err));
  }

  // xdg-open normally hands the URL to a handler and exits at once, so its
  // exit status says whether the URL could be opened.  Some handlers keep
  // it running until the opened application exits; past kLaunchWait, stop
  // blocking the platform thread, count the launch as started and reap the
  // child on its own thread.
  int status = 0;
  const auto deadline = std::chrono::steady_clock::now() + kLaunchWait;
  for (;;) {
    const pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      break;
    }
    if (r == -1 && errno == ECHILD) {
      // Reaped elsewhere (SIGCHLD set to SIG_IGN): started, status unknown.
      return ErrorOr<std::optional<std::string>>{std::nullopt};
    }
    if (r == -1 && errno != EINTR) {
      return FlutterError("open_error",
                          std::string("waitpid: ") + std::strerror(errno));
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      std::thread([pid] {
        int s = 0;
        while (waitpid(pid, &s, 0) == -1 && errno == EINTR) {
        }
      }).detach();
      return ErrorOr<std::optional<std::string>>{std::nullopt};
    }
    std::this_thread::sleep_for(kPollInterval);
  }

  if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
    return ErrorOr<std::optional<std::string>>{std::nullopt};
  }
  std::ostringstream error_message;
  error_message << "Failed to open " << url << ": ";
  if (WIFEXITED(status)) {
    error_message << "xdg-open exited with " << WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    error_message << "xdg-open killed by signal " << WTERMSIG(status);
  } else {
    error_message << "wait status " << status;
  }
  return FlutterError("open_error", error_message.str());
}

}  // namespace url_launcher_linux
