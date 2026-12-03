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
#include <string.h>

#include <string>

#include "rapidjson/rapidjson.h"

#include "rapidjson/document.h"
#include "rapidjson/writer.h"

#include "hash_table.h"
#include "plugins/common/common.h"

namespace plugin_secure_storage {

// The app's items, kept as one JSON object in one Secret Service item.
// The item belongs to schema kSchemaName with an "app" attribute naming the
// app (its bundle path), so two apps on one Secret Service, or another
// program, do not share it.  Items stored by earlier versions, under the
// generic schema "default" with no attributes, move to it on first read.
// Calls block on D-Bus; the plugin makes them off the platform thread.
class Keyring {
 public:
  static constexpr char kSchemaName[] =
      "com.toyotaconnected.ivi.secure_storage";

  // |app| names the app whose items these are.  |cancellable|, if given,
  // ends a blocked call when cancelled; it must outlive the Keyring.
  explicit Keyring(std::string app, GCancellable* cancellable = nullptr)
      : app_(std::move(app)), cancellable_(cancellable) {
    schema_.name = kSchemaName;
    schema_.flags = SECRET_SCHEMA_NONE;
    schema_.attributes[0] = {"app", SECRET_SCHEMA_ATTRIBUTE_STRING};
    // The table keeps the pointer, so app_ must not move: no copies.
    attributes_.insert("app", app_.c_str());

    legacy_schema_.name = kLegacySchemaName;
    legacy_schema_.flags = SECRET_SCHEMA_NONE;
    legacy_schema_.attributes[0] = {"account", SECRET_SCHEMA_ATTRIBUTE_STRING};
  }

  Keyring(const Keyring&) = delete;
  Keyring& operator=(const Keyring&) = delete;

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
    if (root.HasMember(key) && root[key].IsString()) {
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
    return Store(&schema_, attributes_.getGHashTable(), d);
  }

  // The stored items, always as an object.  |ok|, when given, is false when
  // the keyring could not be read: the object is then empty but the keyring
  // is not, and must not be stored over.
  rapidjson::Document readFromKeyring(bool* ok = nullptr) {
    rapidjson::Document d;
    if (ok != nullptr) {
      *ok = false;
    }
    bool failed = false;
    gchar* result = Lookup(&schema_, attributes_.getGHashTable(), &failed);
    if (failed) {
      d.SetObject();
      return d;
    }
    if (result == nullptr) {
      // Nothing under this schema yet: items stored by an earlier version
      // move here.
      HashTable none;
      result = Lookup(&legacy_schema_, none.getGHashTable(), &failed);
      if (failed) {
        d.SetObject();
        return d;  // not read; do not start an empty item over them
      }
      if (result != nullptr) {
        const bool parsed = Parse(result, d);
        secret_password_free(result);
        result = nullptr;
        if (parsed) {
          if (!Store(&schema_, attributes_.getGHashTable(), d)) {
            d.SetObject();
            return d;  // not moved: keep the old item, store nothing
          }
          GError* err = nullptr;
          secret_password_clearv_sync(&legacy_schema_, none.getGHashTable(),
                                      cancellable_, &err);
          if (err) {
            ihs::log::error("[Keyring] clearing the old item failed: {}",
                            err->message);
            g_clear_error(&err);
          }
          ihs::log::info("[Keyring] items moved to {}", kSchemaName);
          if (ok != nullptr) {
            *ok = true;
          }
          return d;
        }
        // Unparsable: leave it, and start empty under the new schema.
      }
    }

    if (ok != nullptr) {
      *ok = true;
    }
    const bool parsed = result != nullptr && Parse(result, d);
    secret_password_free(result);
    if (parsed) {
      return d;
    }

    // No item yet, or one that is not a JSON object: start an empty one.
    d.SetObject();
    this->storeToKeyring(d);
    return d;
  }

 private:
  // What earlier versions stored under: the label as schema name ("default"
  // for the plugin), an "account" attribute declared but never set.
  static constexpr char kLegacySchemaName[] = "default";

  // The lookup's result, to be freed with secret_password_free; null when
  // there is no item.  |failed| is set when the keyring could not be read
  // (locked, no Secret Service, cancelled).
  gchar* Lookup(const SecretSchema* schema, GHashTable* attrs, bool* failed) {
    GError* err = nullptr;
    gchar* result =
        secret_password_lookupv_sync(schema, attrs, cancellable_, &err);
    *failed = err != nullptr;
    if (err) {
      ihs::log::error("[Keyring] lookup failed: {}", err->message);
      g_clear_error(&err);
      secret_password_free(result);
      return nullptr;
    }
    return result;
  }

  // Parses |json| into |d| as an object; "null" (stored on first use by
  // earlier versions) reads as an empty one.  False for anything else.
  static bool Parse(const gchar* json, rapidjson::Document& d) {
    if (json[0] == '\0' || d.Parse(json).HasParseError()) {
      return false;
    }
    if (d.IsNull()) {
      d.SetObject();
    }
    return d.IsObject();
  }

  bool Store(const SecretSchema* schema,
             GHashTable* attrs,
             rapidjson::Document& d) {
    GError* err = nullptr;

    rapidjson::StringBuffer buffer;
    rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
    d.Accept(writer);

    const bool result = secret_password_storev_sync(
                            schema, attrs, nullptr, kItemLabel,
                            buffer.GetString(), cancellable_, &err) != FALSE;
    // The buffer holds every item in the clear.
    explicit_bzero(const_cast<char*>(buffer.GetString()), buffer.GetSize());

    if (err) {
      ihs::log::error("[Keyring] store failed: {}", err->message);
      g_clear_error(&err);
    }

    return result;
  }

  static constexpr char kItemLabel[] = "Flutter secure storage";

  std::string app_;
  GCancellable* cancellable_;
  HashTable attributes_;
  SecretSchema schema_{};
  SecretSchema legacy_schema_{};
};

}  // namespace plugin_secure_storage
