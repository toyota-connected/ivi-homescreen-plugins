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

#include "secure_storage_plugin.h"

#include <filesystem>

#include <glib.h>

#include "plugins/common/glib/main_loop.h"

#include "messages.h"

#include <flutter/plugin_registrar.h>

namespace plugin_secure_storage {

namespace {

// The app's bundle path, from its flutter_assets folder:
// <bundle>/data/flutter_assets.
std::string BundlePath(const char* asset_folder) {
  std::filesystem::path p(asset_folder != nullptr ? asset_folder : "");
  while (!p.empty() && !p.has_filename()) {
    p = p.parent_path();  // trailing separators
  }
  if (p.filename() == "flutter_assets" &&
      p.parent_path().filename() == "data") {
    return p.parent_path().parent_path().string();
  }
  return p.string();
}

// A reply waiting on the GLib main loop.  |result| is released, not owned:
// a MethodResult destroyed without a reply sends an empty one, which must
// not reach an engine that is gone.
struct Reply {
  std::shared_ptr<std::atomic<bool>> cancelled;
  flutter::MethodResult<>* result;
  flutter::EncodableValue value;
};

}  // namespace

// static
void SecureStoragePlugin::RegisterWithRegistrar(
    flutter::PluginRegistrar* registrar) {
  // Replies go out from the common GLib main loop's thread.
  plugin_common_glib::MainLoop::GetInstance();

  auto plugin = std::make_unique<SecureStoragePlugin>(
      BundlePath(registrar->flutter_asset_folder()));

  SetUp(registrar->messenger(), plugin.get());

  registrar->AddPlugin(std::move(plugin));
}

SecureStoragePlugin::SecureStoragePlugin(std::string app)
    : cancelled_(std::make_shared<std::atomic<bool>>(false)),
      cancellable_(g_cancellable_new()),
      keyring_(std::move(app), cancellable_),
      worker_(&SecureStoragePlugin::Work, this) {}

SecureStoragePlugin::~SecureStoragePlugin() {
  cancelled_->store(true);
  g_cancellable_cancel(cancellable_);  // ends a call blocked on D-Bus
  {
    std::lock_guard lock(mutex_);
    stop_ = true;
  }
  cv_.notify_one();
  worker_.join();
  // Requests that never ran are dropped with their replies, as above.
  g_object_unref(cancellable_);
}

void SecureStoragePlugin::Run(std::function<flutter::EncodableValue()> work,
                              std::unique_ptr<flutter::MethodResult<>> result) {
  flutter::MethodResult<>* pending = result.release();
  {
    std::lock_guard lock(mutex_);
    queue_.emplace_back([this, work = std::move(work), pending] {
      auto* reply = new Reply{cancelled_, pending, work()};
      g_idle_add_full(
          G_PRIORITY_DEFAULT,
          [](gpointer data) -> gboolean {
            auto* r = static_cast<Reply*>(data);
            if (!r->cancelled->load()) {
              r->result->Success(r->value);
              delete r->result;
            }
            delete r;
            return G_SOURCE_REMOVE;
          },
          reply, nullptr);
    });
  }
  cv_.notify_one();
}

// One request at a time, in order: each is a read-modify-write of the one
// keyring item.
void SecureStoragePlugin::Work() {
  for (;;) {
    std::function<void()> task;
    {
      std::unique_lock lock(mutex_);
      cv_.wait(lock, [this] { return stop_ || !queue_.empty(); });
      if (stop_) {
        return;
      }
      task = std::move(queue_.front());
      queue_.pop_front();
    }
    task();
  }
}

void SecureStoragePlugin::deleteIt(const char* key) {
  keyring_.deleteItem(key);
}

void SecureStoragePlugin::deleteAll() {
  keyring_.deleteKeyring();
}

void SecureStoragePlugin::write(const char* key, const char* value) {
  keyring_.addItem(key, value);
}

flutter::EncodableValue SecureStoragePlugin::read(const char* key) {
  auto str = keyring_.getItem(key);
  if (str.empty()) {
    return flutter::EncodableValue();
  }
  return flutter::EncodableValue(str);
}

flutter::EncodableValue SecureStoragePlugin::readAll() {
  auto result = flutter::EncodableMap{};
  if (auto document = keyring_.readFromKeyring(); document.IsObject()) {
    for (rapidjson::Value::ConstMemberIterator itr = document.MemberBegin();
         itr != document.MemberEnd(); ++itr) {
      if (!itr->value.IsString()) {
        continue;  // written only as strings; skip anything else
      }
      result.emplace(flutter::EncodableValue(itr->name.GetString()),
                     flutter::EncodableValue(itr->value.GetString()));
    }
  }
  return flutter::EncodableValue(result);
}

flutter::EncodableValue SecureStoragePlugin::containsKey(const char* key) {
  const auto document = keyring_.readFromKeyring();
  return flutter::EncodableValue(document.HasMember(key));
}

}  // namespace plugin_secure_storage
