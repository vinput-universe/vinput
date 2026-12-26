#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <systemd/sd-bus.h>
#include <vector>

#include "common/dbus/dbus_interface.h"

namespace vinput::fcitx4 {

struct SdBusDeleter {
  void operator()(sd_bus* bus) const noexcept {
    if (bus) {
      sd_bus_flush_close_unref(bus);
    }
  }
};

struct SdBusSlotDeleter {
  void operator()(sd_bus_slot* slot) const noexcept {
    if (slot) {
      sd_bus_slot_unref(slot);
    }
  }
};

struct DaemonCallbacks {
  std::function<void(vinput::dbus::Status)> on_status_changed;
  std::function<void(const std::string&)> on_recognition_partial;
  std::function<void(const std::string&)> on_recognition_result;
  std::function<void(const std::vector<vinput::dbus::ClientStatus>&)> on_client_statuses;
  std::function<void(const std::string&)> on_error;
};

class DbusClient {
public:
  explicit DbusClient(DaemonCallbacks callbacks);
  ~DbusClient();

  DbusClient(const DbusClient&) = delete;
  DbusClient& operator=(const DbusClient&) = delete;

  bool Connect();
  void Disconnect();

  int GetFd() const;
  int GetEvents() const;
  std::optional<long> GetTimeoutMs() const;
  void ProcessEvents();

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
  using BusPtr = std::unique_ptr<sd_bus, SdBusDeleter>;
  using SlotPtr = std::unique_ptr<sd_bus_slot, SdBusSlotDeleter>;

  static int OnStatusChangedSignal(sd_bus_message* m, void* userdata, sd_bus_error* ret_error);
  static int OnRecognitionPartialSignal(sd_bus_message* m, void* userdata, sd_bus_error* ret_error);
  static int OnRecognitionResultSignal(sd_bus_message* m, void* userdata, sd_bus_error* ret_error);
  static int OnAsyncCallReply(sd_bus_message* m, void* userdata, sd_bus_error* ret_error);
  static int OnGetStatusReply(sd_bus_message* m, void* userdata, sd_bus_error* ret_error);
  static int OnGetClientStatusesReply(sd_bus_message* m, void* userdata, sd_bus_error* ret_error);

  void ReportError(const std::string& message) const;
  void SendActionCall(const char* method_name,
                      const std::function<int(sd_bus_message*)>& append_args);
  bool CallSyncMethod(const char* method_name, const std::string* string_arg, std::string* error);
  SlotPtr SubscribeSignal(const char* signal_name, sd_bus_message_handler_t handler);

  DaemonCallbacks callbacks_;
  BusPtr bus_;
  SlotPtr status_signal_slot_;
  SlotPtr partial_signal_slot_;
  SlotPtr result_signal_slot_;
  SlotPtr action_call_slot_;
  SlotPtr status_call_slot_;
  SlotPtr client_statuses_call_slot_;
  std::uint64_t status_epoch_ = 0;
  std::uint64_t pending_status_query_epoch_ = 0;
  std::uint64_t current_session_token_ = 0;
};

} // namespace vinput::fcitx4
