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

#ifndef PLUGINS_COMMON_GLIB_USER_FILES_H_
#define PLUGINS_COMMON_GLIB_USER_FILES_H_

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <glib-2.0/glib.h>

namespace plugin_common_glib {

// The user's XDG directory |directory| (Pictures, Videos, ...), as glib reads
// it from user-dirs.dirs, or the home directory when none is configured --
// what xdg-user-dir prints, without running it.
std::filesystem::path UserDirectory(GUserDirectory directory);

// A file created for writing, closed when this goes away unless released.
class UserFile {
 public:
  UserFile(std::filesystem::path path, int fd);
  ~UserFile();
  UserFile(UserFile&& other) noexcept;
  UserFile& operator=(UserFile&& other) = delete;
  UserFile(const UserFile&) = delete;
  UserFile& operator=(const UserFile&) = delete;

  const std::filesystem::path& path() const { return path_; }
  int fd() const { return fd_; }

  // Hands the descriptor to the caller, who then closes it.
  int Release();

  // Closes the file, if still open, and deletes it: for a write that failed.
  void Discard();

 private:
  std::filesystem::path path_;
  int fd_;
};

// Creates "<stem>.<extension>" in |directory|, creating the directory (0700)
// if it is missing.  The file is new: an existing file or symlink of that name
// is never opened, and a name already taken gets "_1", "_2", ... after the
// stem.  Returns nullopt, with the reason in |error|, if no file could be
// created.
std::optional<UserFile> CreateUserFile(const std::filesystem::path& directory,
                                       std::string_view stem,
                                       std::string_view extension,
                                       std::error_code& error);

}  // namespace plugin_common_glib

#endif  // PLUGINS_COMMON_GLIB_USER_FILES_H_
