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

#include "user_files.h"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <system_error>
#include <utility>

namespace plugin_common_glib {

namespace {

// Enough for captures made faster than the stem's clock can tell apart.
constexpr int kMaxSuffix = 100;

}  // namespace

std::filesystem::path UserDirectory(const GUserDirectory directory) {
  if (const gchar* dir = g_get_user_special_dir(directory);
      dir != nullptr && dir[0] != '\0') {
    return dir;
  }
  return g_get_home_dir();
}

UserFile::UserFile(std::filesystem::path path, const int fd)
    : path_(std::move(path)), fd_(fd) {}

UserFile::~UserFile() {
  if (fd_ >= 0) {
    close(fd_);
  }
}

UserFile::UserFile(UserFile&& other) noexcept
    : path_(std::move(other.path_)), fd_(std::exchange(other.fd_, -1)) {}

int UserFile::Release() {
  return std::exchange(fd_, -1);
}

void UserFile::Discard() {
  if (fd_ >= 0) {
    close(std::exchange(fd_, -1));
  }
  std::error_code ec;
  std::filesystem::remove(path_, ec);
}

std::optional<UserFile> CreateUserFile(const std::filesystem::path& directory,
                                       const std::string_view stem,
                                       const std::string_view extension,
                                       std::error_code& error) {
  error.clear();
  if (g_mkdir_with_parents(directory.c_str(), 0700) != 0) {
    error.assign(errno, std::generic_category());
    return std::nullopt;
  }

  for (int n = 0; n < kMaxSuffix; ++n) {
    std::string name(stem);
    if (n > 0) {
      name += "_" + std::to_string(n);
    }
    name += ".";
    name += extension;
    auto path = directory / name;

    // O_EXCL never follows a symlink and never opens a file that exists.
    const int fd =
        open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
             0666);
    if (fd >= 0) {
      return UserFile(std::move(path), fd);
    }
    if (errno != EEXIST) {
      error.assign(errno, std::generic_category());
      return std::nullopt;
    }
  }
  error = std::make_error_code(std::errc::file_exists);
  return std::nullopt;
}

}  // namespace plugin_common_glib
