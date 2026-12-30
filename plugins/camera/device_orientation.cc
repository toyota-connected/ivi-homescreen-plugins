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

#include "device_orientation.h"

#include <atomic>
#include <thread>

#include <gio/gio.h>

#include "logging/logging.h"

namespace camera_plugin {

namespace {

constexpr char kService[] = "net.hadess.SensorProxy";
constexpr char kPath[] = "/net/hadess/SensorProxy";
constexpr char kInterface[] = "net.hadess.SensorProxy";

}  // namespace

std::optional<DeviceOrientation> ParseSensorOrientation(
    const std::string_view name) {
  if (name == "normal") {
    return DeviceOrientation::kPortraitUp;
  }
  if (name == "bottom-up") {
    return DeviceOrientation::kPortraitDown;
  }
  if (name == "left-up") {
    return DeviceOrientation::kLandscapeLeft;
  }
  if (name == "right-up") {
    return DeviceOrientation::kLandscapeRight;
  }
  return std::nullopt;
}

struct DeviceOrientationWatcher::Impl {
  OnChange on_change;
  GMainContext* context{g_main_context_new()};
  GMainLoop* loop{g_main_loop_new(context, FALSE)};
  std::thread thread;
  std::atomic<bool> stopping{false};

  ~Impl() {
    g_main_loop_unref(loop);
    g_main_context_unref(context);
  }

  // Reads the orientation property and passes it on.
  void Read(GDBusConnection* bus) const {
    GVariant* reply = g_dbus_connection_call_sync(
        bus, kService, kPath, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", kInterface, "AccelerometerOrientation"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
    if (reply == nullptr) {
      return;
    }
    GVariant* value = nullptr;
    g_variant_get(reply, "(v)", &value);
    if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
      if (const auto orientation =
              ParseSensorOrientation(g_variant_get_string(value, nullptr))) {
        on_change(*orientation);
      }
    }
    g_variant_unref(value);
    g_variant_unref(reply);
  }

  static void OnPropertiesChanged(GDBusConnection* bus,
                                  const gchar* /* sender */,
                                  const gchar* /* path */,
                                  const gchar* /* interface */,
                                  const gchar* /* signal */,
                                  GVariant* /* parameters */,
                                  gpointer data) {
    static_cast<const Impl*>(data)->Read(bus);
  }

  void Run() {
    g_main_context_push_thread_default(context);
    GError* error = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &error);
    if (bus == nullptr) {
      ihs::log::debug("[camera_plugin] no system bus: {}", error->message);
      g_error_free(error);
      g_main_context_pop_thread_default(context);
      return;
    }
    GVariant* claimed = g_dbus_connection_call_sync(
        bus, kService, kPath, kInterface, "ClaimAccelerometer", nullptr,
        nullptr, G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &error);
    if (claimed == nullptr) {
      ihs::log::debug("[camera_plugin] no accelerometer: {}", error->message);
      g_error_free(error);
    } else {
      g_variant_unref(claimed);
      const guint subscription = g_dbus_connection_signal_subscribe(
          bus, kService, "org.freedesktop.DBus.Properties", "PropertiesChanged",
          kPath, kInterface, G_DBUS_SIGNAL_FLAGS_NONE, &OnPropertiesChanged,
          this, nullptr);
      Read(bus);
      // Checks for a stop now and then: a quit before the loop runs would be
      // lost.
      GSource* check = g_timeout_source_new(200);
      g_source_set_callback(
          check,
          [](gpointer data) -> gboolean {
            auto* impl = static_cast<Impl*>(data);
            if (impl->stopping) {
              g_main_loop_quit(impl->loop);
            }
            return G_SOURCE_CONTINUE;
          },
          this, nullptr);
      g_source_attach(check, context);
      if (!stopping) {
        g_main_loop_run(loop);
      }
      g_source_destroy(check);
      g_source_unref(check);
      g_dbus_connection_signal_unsubscribe(bus, subscription);
      GVariant* released = g_dbus_connection_call_sync(
          bus, kService, kPath, kInterface, "ReleaseAccelerometer", nullptr,
          nullptr, G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, nullptr);
      if (released != nullptr) {
        g_variant_unref(released);
      }
    }
    g_object_unref(bus);
    g_main_context_pop_thread_default(context);
  }
};

DeviceOrientationWatcher::DeviceOrientationWatcher(OnChange on_change)
    : impl_(std::make_unique<Impl>()) {
  impl_->on_change = std::move(on_change);
  impl_->thread = std::thread([impl = impl_.get()] { impl->Run(); });
}

DeviceOrientationWatcher::~DeviceOrientationWatcher() {
  impl_->stopping = true;
  g_main_context_wakeup(impl_->context);
  impl_->thread.join();
}

}  // namespace camera_plugin
