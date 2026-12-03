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

#pragma once

#include <libsecret/secret.h>

#include "rapidjson/rapidjson.h"

#include "rapidjson/document.h"
#include "rapidjson/writer.h"

#include "hash_table.h"
#include "plugins/common/common.h"

namespace plugin_secure_storage {

class Keyring {
  HashTable attributes_;
  std::string label_;
  SecretSchema schema_{};

 public:
  explicit Keyring(const char* label = "default") : label_(label) {
    schema_ = {};
    schema_.name = label_.c_str();
    schema_.flags = SECRET_SCHEMA_NONE;
    schema_.attributes->name = "account";
    schema_.attributes->type = SECRET_SCHEMA_ATTRIBUTE_STRING;
  }

  bool addItem(const char* key, const char* value) {
    bool ok = false;
    rapidjson::Document root = readFromKeyring(&ok);
    if (!ok) {
      return false;  // storing would replace every item with this one
    }
    if (root.HasMember(key) && root[key].IsString()) {
      root.RemoveMember(key);
    }
    rapidjson::Value k(key, root.GetAllocator());
    rapidjson::Value v(value, root.GetAllocator());
    root.AddMember(k, v, root.GetAllocator());
    return this->storeToKeyring(root);
  }

  std::string getItem(const char* key) {
    rapidjson::Document root = readFromKeyring();
    if (root.IsObject() && root.HasMember(key) && root[key].IsString()) {
      return root[key].GetString();
    }
    return "";
  }

  void deleteItem(const char* key) {
    bool ok = false;
    rapidjson::Document root = readFromKeyring(&ok);
    if (!ok) {
      return;  // storing would erase every item
    }
    if (root.HasMember(key)) {
      root.RemoveMember(key);
    }
    this->storeToKeyring(root);
  }

  bool deleteKeyring() {
    rapidjson::Document d;
    d.SetObject();
    return this->storeToKeyring(d);
  }

  bool storeToKeyring(rapidjson::Document& d) {
    GError* err = nullptr;

    rapidjson::StringBuffer buffer;
    buffer.Clear();
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    d.Accept(writer);

    const bool result =
        secret_password_storev_sync(&schema_, attributes_.getGHashTable(),
                                    nullptr, label_.c_str(), buffer.GetString(),
                                    nullptr, &err) != FALSE;

    if (err) {
      ihs::log::error("[Keyring] storeToKeyring failed: {}", err->message);
      g_clear_error(&err);
    }

    return result;
  }

  // The stored items, always as an object.  |ok|, when given, is false when
  // the keyring could not be read: the object is then empty but the keyring
  // is not, and must not be stored over.
  rapidjson::Document readFromKeyring(bool* ok = nullptr) {
    rapidjson::Document d;
    GError* err = nullptr;
    if (ok != nullptr) {
      *ok = false;
    }

    gchar* result = secret_password_lookupv_sync(
        &schema_, attributes_.getGHashTable(), nullptr, &err);

    if (err) {
      // The keyring is locked, or no Secret Service answered.  Report an
      // empty object without storing it: that would overwrite what the
      // keyring holds.
      ihs::log::error("[Keyring] readFromKeyring failed: {}", err->message);
      g_clear_error(&err);
      secret_password_free(result);
      d.SetObject();
      return d;
    }

    if (ok != nullptr) {
      *ok = true;
    }
    // Parse copies the string, so the secret can be wiped and freed now.
    const bool parsed = result != nullptr && result[0] != '\0' &&
                        !d.Parse(result).HasParseError();
    secret_password_free(result);
    if (parsed && d.IsNull()) {
      d.SetObject();  // "null": stored on first use by earlier versions
    }
    if (parsed && d.IsObject()) {
      return d;
    }

    // No entry yet, or one that is not a JSON object: start an empty one.
    d.SetObject();
    this->storeToKeyring(d);
    return d;
  }
};

}  // namespace plugin_secure_storage
