#include "ibus/dbus/dbus_client.h"

#include <cstdint>
#include <cstring>
#include <gio/gio.h>
#include <glib-object.h>
#include <glib.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/dbus/dbus_interface.h"
#include "common/runtime/runtime_defaults.h"

namespace vinput::ibus {

namespace {

std::string ExtractSingleString(GVariant* parameters) {
  if (parameters == nullptr || g_variant_is_of_type(parameters, G_VARIANT_TYPE("(s)")) == FALSE) {
    return {};
  }
  const gchar* text = nullptr;
  g_variant_get(parameters, "(&s)", &text);
  return text != nullptr ? std::string(text) : std::string();
}

std::pair<std::string, std::uint64_t> ExtractStatusAndToken(GVariant* parameters) {
  if (parameters == nullptr || g_variant_is_of_type(parameters, G_VARIANT_TYPE("(st)")) == FALSE) {
    return {};
  }
  const gchar* text = nullptr;
  guint64 token = 0;
  g_variant_get(parameters, "(&st)", &text, &token);
  return {text != nullptr ? std::string(text) : std::string(), static_cast<std::uint64_t>(token)};
}

bool ParseClientStatusesVariant(GVariant* result,
                                std::vector<vinput::dbus::ClientStatus>* statuses) {
  if (result == nullptr || statuses == nullptr ||
      g_variant_is_of_type(result, G_VARIANT_TYPE("(a(sbx))")) == FALSE) {
    return false;
  }
  GVariantIter* iter = nullptr;
  g_variant_get(result, "(a(sbx))", &iter);
  if (iter == nullptr) {
    return false;
  }
  std::vector<vinput::dbus::ClientStatus> parsed;
  const gchar* id = nullptr;
  gboolean running = FALSE;
  gint64 pid = -1;
  while (g_variant_iter_loop(iter, "(&sbx)", &id, &running, &pid) != FALSE) {
    parsed.push_back(vinput::dbus::ClientStatus{
        .id = id != nullptr ? std::string(id) : std::string(),
        .running = running != FALSE,
        .pid = static_cast<std::int64_t>(pid),
    });
  }
  g_variant_iter_free(iter);
  *statuses = std::move(parsed);
  return true;
}

struct AsyncCallContext {
  DbusClient* client = nullptr;
  std::weak_ptr<bool> alive;
};

DbusClient* LockAliveClient(const AsyncCallContext* ctx) {
  if (ctx == nullptr) {
    return nullptr;
  }
  const auto token = ctx->alive.lock();
  return (token != nullptr && *token) ? ctx->client : nullptr;
}

void UnrefFloating(GVariant* parameters) {
  if (parameters != nullptr) {
    g_variant_unref(g_variant_ref_sink(parameters));
  }
}

} // namespace

DbusClient::DbusClient(DaemonCallbacks callbacks) : callbacks_(std::move(callbacks)) {}

DbusClient::~DbusClient() {
  Disconnect();
}

bool DbusClient::Connect() {
  if (connection_ != nullptr) {
    return true;
  }

  GError* error = nullptr;
  connection_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
  if (connection_ == nullptr) {
    const std::string msg = (error != nullptr && error->message != nullptr)
                                ? error->message
                                : "Failed to connect session bus";
    if (error != nullptr) {
      g_error_free(error);
    }
    ReportError(msg);
    return false;
  }

  cancellable_ = g_cancellable_new();
  signal_sub_id_ = g_dbus_connection_signal_subscribe(
      connection_, vinput::dbus::kBusName, vinput::dbus::kInterface, nullptr,
      vinput::dbus::kObjectPath, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &DbusClient::OnSignalReceived,
      this, nullptr);
  return true;
}

void DbusClient::Disconnect() {
  if (alive_token_ != nullptr) {
    *alive_token_ = false;
  }
  alive_token_ = std::make_shared<bool>(true);
  if (cancellable_ != nullptr) {
    g_cancellable_cancel(cancellable_);
    g_object_unref(cancellable_);
    cancellable_ = nullptr;
  }
  if (connection_ != nullptr) {
    if (signal_sub_id_ != 0) {
      g_dbus_connection_signal_unsubscribe(connection_, signal_sub_id_);
      signal_sub_id_ = 0;
    }
    g_object_unref(connection_);
    connection_ = nullptr;
  }
}

void DbusClient::StartRecording() {
  ++status_epoch_;
  CallAsync(vinput::dbus::kMethodStartRecording, nullptr, &DbusClient::OnAsyncCallFinished);
}

void DbusClient::StartCommandRecording(const std::string& selected_text) {
  ++status_epoch_;
  CallAsync(vinput::dbus::kMethodStartCommandRecording, g_variant_new("(s)", selected_text.c_str()),
            &DbusClient::OnAsyncCallFinished);
}

void DbusClient::StopRecording(const std::string& scene_id) {
  ++status_epoch_;
  CallAsync(vinput::dbus::kMethodStopRecording,
            g_variant_new("(st)", scene_id.c_str(), static_cast<guint64>(current_session_token_)),
            &DbusClient::OnAsyncCallFinished);
}

void DbusClient::CancelOperation(bool commit_raw_text) {
  ++status_epoch_;
  CallAsync(vinput::dbus::kMethodCancelOperation,
            g_variant_new("(bt)", commit_raw_text ? TRUE : FALSE,
                          static_cast<guint64>(current_session_token_)),
            &DbusClient::OnAsyncCallFinished);
}

void DbusClient::QueryStatus() {
  pending_status_query_epoch_ = status_epoch_;
  CallAsync(vinput::dbus::kMethodGetStatus, nullptr, &DbusClient::OnGetStatusFinished);
}

void DbusClient::QueryClientStatuses() {
  CallAsync(vinput::dbus::kMethodGetClientStatuses, nullptr,
            &DbusClient::OnGetClientStatusesFinished);
}

bool DbusClient::ReloadAsrBackend(std::string* error) {
  return CallSync(vinput::dbus::kMethodReloadAsrBackend, nullptr, error);
}

bool DbusClient::StartClient(const std::string& client_id, std::string* error) {
  return CallSync(vinput::dbus::kMethodStartClient, g_variant_new("(s)", client_id.c_str()), error);
}

bool DbusClient::StopClient(const std::string& client_id, std::string* error) {
  return CallSync(vinput::dbus::kMethodStopClient, g_variant_new("(s)", client_id.c_str()), error);
}

bool DbusClient::GetClientStatuses(std::vector<vinput::dbus::ClientStatus>* statuses) {
  if (statuses == nullptr || !Connect()) {
    return false;
  }
  GError* error = nullptr;
  GVariant* result = g_dbus_connection_call_sync(
      connection_, vinput::dbus::kBusName, vinput::dbus::kObjectPath, vinput::dbus::kInterface,
      vinput::dbus::kMethodGetClientStatuses, nullptr, G_VARIANT_TYPE("(a(sbx))"),
      G_DBUS_CALL_FLAGS_NONE, static_cast<gint>(vinput::runtime::kDbusCallTimeoutMs), cancellable_,
      &error);
  if (result == nullptr) {
    if (error != nullptr) {
      g_error_free(error);
    }
    return false;
  }
  const bool ok = ParseClientStatusesVariant(result, statuses);
  g_variant_unref(result);
  return ok;
}

void DbusClient::CallAsync(const char* method_name, GVariant* parameters,
                           GAsyncReadyCallback callback) {
  if (!Connect()) {
    UnrefFloating(parameters);
    return;
  }

  auto ctx = std::make_unique<AsyncCallContext>(AsyncCallContext{
      .client = this,
      .alive = alive_token_,
  });
  g_dbus_connection_call(connection_, vinput::dbus::kBusName, vinput::dbus::kObjectPath,
                         vinput::dbus::kInterface, method_name, parameters, nullptr,
                         G_DBUS_CALL_FLAGS_NONE,
                         static_cast<gint>(vinput::runtime::kDbusCallTimeoutMs), cancellable_,
                         callback, ctx.release());
}

bool DbusClient::CallSync(const char* method_name, GVariant* parameters, std::string* error) {
  if (!Connect()) {
    UnrefFloating(parameters);
    if (error != nullptr) {
      *error = "D-Bus connection unavailable";
    }
    return false;
  }
  GError* gerr = nullptr;
  GVariant* result = g_dbus_connection_call_sync(
      connection_, vinput::dbus::kBusName, vinput::dbus::kObjectPath, vinput::dbus::kInterface,
      method_name, parameters, nullptr, G_DBUS_CALL_FLAGS_NONE,
      static_cast<gint>(vinput::runtime::kDbusCallTimeoutMs), cancellable_, &gerr);
  if (result == nullptr) {
    if (error != nullptr) {
      *error = (gerr != nullptr && gerr->message != nullptr) ? gerr->message : "D-Bus call failed";
    }
    if (gerr != nullptr) {
      g_error_free(gerr);
    }
    return false;
  }
  g_variant_unref(result);
  return true;
}

void DbusClient::OnSignalReceived(GDBusConnection* /*connection*/, const gchar* /*sender_name*/,
                                  const gchar* /*object_path*/, const gchar* /*interface_name*/,
                                  const gchar* signal_name, GVariant* parameters,
                                  gpointer user_data) {
  auto* self = static_cast<DbusClient*>(user_data);
  if (self != nullptr && signal_name != nullptr) {
    self->HandleSignal(signal_name, parameters);
  }
}

void DbusClient::HandleSignal(const char* signal_name, GVariant* parameters) {
  if (std::strcmp(signal_name, vinput::dbus::kSignalStatusChanged) == 0) {
    ++status_epoch_;
    const auto [status_str, token] = ExtractStatusAndToken(parameters);
    current_session_token_ = token;
    if (callbacks_.on_status_changed) {
      callbacks_.on_status_changed(vinput::dbus::StringToStatus(status_str));
    }
    return;
  }
  if (std::strcmp(signal_name, vinput::dbus::kSignalRecognitionPartial) == 0) {
    if (callbacks_.on_recognition_partial) {
      callbacks_.on_recognition_partial(ExtractSingleString(parameters));
    }
    return;
  }
  if (std::strcmp(signal_name, vinput::dbus::kSignalRecognitionResult) == 0) {
    if (callbacks_.on_recognition_result) {
      callbacks_.on_recognition_result(ExtractSingleString(parameters));
    }
  }
}

void DbusClient::OnAsyncCallFinished(GObject* source_object, GAsyncResult* res,
                                     gpointer user_data) {
  const std::unique_ptr<AsyncCallContext> ctx(static_cast<AsyncCallContext*>(user_data));
  DbusClient* self = LockAliveClient(ctx.get());
  GError* error = nullptr;
  GVariant* result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), res, &error);
  if (result != nullptr) {
    if (self != nullptr && g_variant_is_of_type(result, G_VARIANT_TYPE("(t)")) != FALSE) {
      guint64 token = 0;
      g_variant_get(result, "(t)", &token);
      if (token != 0) {
        self->current_session_token_ = static_cast<std::uint64_t>(token);
      }
    }
    g_variant_unref(result);
    return;
  }
  if (error != nullptr) {
    const bool cancelled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) != FALSE;
    const std::string msg = error->message != nullptr ? error->message : "D-Bus call failed";
    g_error_free(error);
    if (!cancelled && self != nullptr) {
      self->ReportError(msg);
    }
  }
}

void DbusClient::OnGetStatusFinished(GObject* source_object, GAsyncResult* res,
                                     gpointer user_data) {
  const std::unique_ptr<AsyncCallContext> ctx(static_cast<AsyncCallContext*>(user_data));
  DbusClient* self = LockAliveClient(ctx.get());
  GError* error = nullptr;
  GVariant* result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), res, &error);
  if (result == nullptr) {
    if (error != nullptr) {
      const bool cancelled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) != FALSE;
      const std::string msg = error->message != nullptr ? error->message : "GetStatus failed";
      g_error_free(error);
      if (!cancelled && self != nullptr) {
        self->ReportError(msg);
      }
    }
    return;
  }

  const auto [status_str, token] = ExtractStatusAndToken(result);
  g_variant_unref(result);
  if (self != nullptr && self->pending_status_query_epoch_ == self->status_epoch_) {
    self->current_session_token_ = token;
    if (self->callbacks_.on_status_changed) {
      self->callbacks_.on_status_changed(vinput::dbus::StringToStatus(status_str));
    }
  }
}

void DbusClient::OnGetClientStatusesFinished(GObject* source_object, GAsyncResult* res,
                                             gpointer user_data) {
  const std::unique_ptr<AsyncCallContext> ctx(static_cast<AsyncCallContext*>(user_data));
  DbusClient* self = LockAliveClient(ctx.get());
  GError* error = nullptr;
  GVariant* result = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source_object), res, &error);
  if (result == nullptr) {
    if (error != nullptr) {
      g_error_free(error);
    }
    return;
  }
  std::vector<vinput::dbus::ClientStatus> statuses;
  const bool ok = ParseClientStatusesVariant(result, &statuses);
  g_variant_unref(result);
  if (ok && self != nullptr && self->callbacks_.on_client_statuses) {
    self->callbacks_.on_client_statuses(statuses);
  }
}

void DbusClient::ReportError(const std::string& message) const {
  if (callbacks_.on_error) {
    callbacks_.on_error(message);
  }
}

} // namespace vinput::ibus
