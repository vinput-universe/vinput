#pragma once

#include <cstdint>
#include <functional>
#include <gio/gio.h>
#include <glib-object.h>
#include <glib.h>
#include <memory>
#include <string>
#include <vector>

#include "common/dbus/dbus_interface.h"

namespace vinput::ibus {

struct DaemonCallbacks {
  std::function<void(vinput::dbus::Status)> on_status_changed;
  std::function<void(const std::string&)> on_recognition_partial;
  std::function<void(const std::string&)> on_recognition_result;
  std::function<void(const std::string&)> on_error;
  std::function<void(const std::vector<vinput::dbus::ClientStatus>&)> on_client_statuses;
};

class DbusClient {
public:
  explicit DbusClient(DaemonCallbacks callbacks);
  ~DbusClient();

  DbusClient(const DbusClient&) = delete;
  DbusClient& operator=(const DbusClient&) = delete;

  bool Connect();
  void Disconnect();

  void StartRecording();
  void StartCommandRecording(const std::string& selected_text);
  void StopRecording(const std::string& scene_id = {});
  void CancelOperation(bool commit_raw_text = false);
  void QueryStatus();
  void QueryClientStatuses();

  bool ReloadAsrBackend(std::string* error = nullptr);
  bool StartClient(const std::string& client_id, std::string* error = nullptr);
  bool StopClient(const std::string& client_id, std::string* error = nullptr);
  bool GetClientStatuses(std::vector<vinput::dbus::ClientStatus>* statuses);

private:
  static void OnSignalReceived(GDBusConnection* connection, const gchar* sender_name,
                               const gchar* object_path, const gchar* interface_name,
                               const gchar* signal_name, GVariant* parameters, gpointer user_data);

  static void OnAsyncCallFinished(GObject* source_object, GAsyncResult* res, gpointer user_data);
  static void OnGetStatusFinished(GObject* source_object, GAsyncResult* res, gpointer user_data);
  static void OnGetClientStatusesFinished(GObject* source_object, GAsyncResult* res,
                                          gpointer user_data);

  void HandleSignal(const char* signal_name, GVariant* parameters);
  void CallAsync(const char* method_name, GVariant* parameters, GAsyncReadyCallback callback);
  bool CallSync(const char* method_name, GVariant* parameters, std::string* error);
  void ReportError(const std::string& message) const;

  DaemonCallbacks callbacks_;
  std::shared_ptr<bool> alive_token_ = std::make_shared<bool>(true);
  GDBusConnection* connection_ = nullptr;
  guint signal_sub_id_ = 0;
  GCancellable* cancellable_ = nullptr;
  std::uint64_t status_epoch_ = 0;
  std::uint64_t pending_status_query_epoch_ = 0;
  std::uint64_t current_session_token_ = 0;
};

} // namespace vinput::ibus
