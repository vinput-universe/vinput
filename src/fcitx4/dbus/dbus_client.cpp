#include "fcitx4/dbus/dbus_client.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <limits>
#include <utility>

#include "common/runtime/runtime_defaults.h"

namespace vinput::fcitx4 {

namespace {

constexpr std::uint64_t kDbusTimeoutUsec =
    static_cast<std::uint64_t>(vinput::runtime::kDbusCallTimeoutMs) * 1000ULL;

struct SdBusMessageDeleter {
  void operator()(sd_bus_message* msg) const noexcept {
    if (msg) {
      sd_bus_message_unref(msg);
    }
  }
};

using MessagePtr = std::unique_ptr<sd_bus_message, SdBusMessageDeleter>;

struct ScopedBusError {
  sd_bus_error err = SD_BUS_ERROR_NULL;
  ~ScopedBusError() { sd_bus_error_free(&err); }

  std::string Message(int ret) const {
    if (err.message) {
      return std::string(err.message);
    }
    if (err.name) {
      return std::string(err.name);
    }
    return ret < 0 ? std::string(std::strerror(-ret)) : "D-Bus call failed";
  }
};

std::string ReadSingleString(sd_bus_message* m) {
  const char* text = nullptr;
  if (!m || sd_bus_message_read(m, "s", &text) < 0 || !text) {
    return {};
  }
  return std::string(text);
}

std::pair<std::string, std::uint64_t> ReadStatusAndToken(sd_bus_message* m) {
  const char* text = nullptr;
  uint64_t token = 0;
  if (!m || sd_bus_message_read(m, "st", &text, &token) < 0 || !text) {
    return {};
  }
  return {std::string(text), token};
}

std::string ExtractBusError(sd_bus_message* m) {
  if (!m) {
    return "D-Bus call failed";
  }
  const sd_bus_error* err = sd_bus_message_get_error(m);
  if (err && err->message) {
    return std::string(err->message);
  }
  if (err && err->name) {
    return std::string(err->name);
  }
  return "D-Bus call failed";
}

std::uint64_t MonotonicNowUsec() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return static_cast<std::uint64_t>(ts.tv_sec) * 1000000ULL +
         static_cast<std::uint64_t>(ts.tv_nsec) / 1000ULL;
}

bool ParseClientStatusesMessage(sd_bus_message* reply,
                                std::vector<vinput::dbus::ClientStatus>* statuses) {
  if (!reply || !statuses || sd_bus_message_enter_container(reply, 'a', "(sbx)") < 0) {
    return false;
  }
  std::vector<vinput::dbus::ClientStatus> parsed;
  const char* id = nullptr;
  int running = 0;
  std::int64_t pid = -1;
  while (sd_bus_message_read(reply, "(sbx)", &id, &running, &pid) > 0) {
    parsed.push_back({
        .id = id ? std::string(id) : std::string(),
        .running = (running != 0),
        .pid = pid,
    });
  }
  sd_bus_message_exit_container(reply);
  *statuses = std::move(parsed);
  return true;
}

} // namespace

DbusClient::DbusClient(DaemonCallbacks callbacks) : callbacks_(std::move(callbacks)) {}

DbusClient::~DbusClient() {
  Disconnect();
}

DbusClient::SlotPtr DbusClient::SubscribeSignal(const char* signal_name,
                                                sd_bus_message_handler_t handler) {
  sd_bus_slot* raw_slot = nullptr;
  const int ret =
      sd_bus_match_signal(bus_.get(), &raw_slot, vinput::dbus::kBusName, vinput::dbus::kObjectPath,
                          vinput::dbus::kInterface, signal_name, handler, this);
  if (ret < 0) {
    return nullptr;
  }
  return SlotPtr(raw_slot);
}

bool DbusClient::Connect() {
  if (bus_) {
    return true;
  }

  sd_bus* raw_bus = nullptr;
  const int ret = sd_bus_open_user(&raw_bus);
  if (ret < 0 || !raw_bus) {
    ReportError(std::strerror(-ret));
    return false;
  }
  bus_.reset(raw_bus);

  status_signal_slot_ =
      SubscribeSignal(vinput::dbus::kSignalStatusChanged, &DbusClient::OnStatusChangedSignal);
  partial_signal_slot_ = SubscribeSignal(vinput::dbus::kSignalRecognitionPartial,
                                         &DbusClient::OnRecognitionPartialSignal);
  result_signal_slot_ = SubscribeSignal(vinput::dbus::kSignalRecognitionResult,
                                        &DbusClient::OnRecognitionResultSignal);
  if (!status_signal_slot_ || !partial_signal_slot_ || !result_signal_slot_) {
    Disconnect();
    ReportError("Failed to subscribe to vinput-daemon D-Bus signals");
    return false;
  }
  return true;
}

void DbusClient::Disconnect() {
  action_call_slot_.reset();
  status_call_slot_.reset();
  client_statuses_call_slot_.reset();
  status_signal_slot_.reset();
  partial_signal_slot_.reset();
  result_signal_slot_.reset();
  bus_.reset();
}

int DbusClient::GetFd() const {
  return bus_ ? sd_bus_get_fd(bus_.get()) : -1;
}

int DbusClient::GetEvents() const {
  return bus_ ? sd_bus_get_events(bus_.get()) : 0;
}

std::optional<long> DbusClient::GetTimeoutMs() const {
  if (!bus_) {
    return std::nullopt;
  }
  std::uint64_t timeout_usec = 0;
  if (sd_bus_get_timeout(bus_.get(), &timeout_usec) < 0 ||
      timeout_usec == std::numeric_limits<std::uint64_t>::max()) {
    return std::nullopt;
  }
  const std::uint64_t now_usec = MonotonicNowUsec();
  if (timeout_usec <= now_usec) {
    return 0L;
  }
  const std::uint64_t diff_ms = (timeout_usec - now_usec + 999ULL) / 1000ULL;
  const auto clamped = std::min<std::uint64_t>(
      diff_ms, static_cast<std::uint64_t>(std::numeric_limits<long>::max()));
  return static_cast<long>(clamped);
}

void DbusClient::ProcessEvents() {
  if (!bus_) {
    return;
  }
  while (sd_bus_process(bus_.get(), nullptr) > 0) {
  }
}

void DbusClient::SendActionCall(const char* method_name,
                                const std::function<int(sd_bus_message*)>& append_args) {
  ++status_epoch_;
  if (!Connect()) {
    return;
  }
  action_call_slot_.reset();

  sd_bus_message* raw_msg = nullptr;
  int ret = sd_bus_message_new_method_call(bus_.get(), &raw_msg, vinput::dbus::kBusName,
                                           vinput::dbus::kObjectPath, vinput::dbus::kInterface,
                                           method_name);
  MessagePtr msg(raw_msg);
  if (ret >= 0 && append_args) {
    ret = append_args(msg.get());
  }
  if (ret >= 0) {
    sd_bus_slot* raw_slot = nullptr;
    ret = sd_bus_call_async(bus_.get(), &raw_slot, msg.get(), &DbusClient::OnAsyncCallReply, this,
                            kDbusTimeoutUsec);
    if (ret >= 0) {
      action_call_slot_.reset(raw_slot);
    }
  }
  if (ret < 0) {
    ReportError(std::strerror(-ret));
  }
}

bool DbusClient::CallSyncMethod(const char* method_name, const std::string* string_arg,
                                std::string* error) {
  if (!Connect()) {
    if (error) {
      *error = "D-Bus connection unavailable";
    }
    return false;
  }
  sd_bus_message* raw_msg = nullptr;
  int ret = sd_bus_message_new_method_call(bus_.get(), &raw_msg, vinput::dbus::kBusName,
                                           vinput::dbus::kObjectPath, vinput::dbus::kInterface,
                                           method_name);
  MessagePtr msg(raw_msg);
  if (ret >= 0 && string_arg != nullptr) {
    ret = sd_bus_message_append(msg.get(), "s", string_arg->c_str());
  }
  ScopedBusError bus_err;
  sd_bus_message* raw_reply = nullptr;
  if (ret >= 0) {
    ret = sd_bus_call(bus_.get(), msg.get(), kDbusTimeoutUsec, &bus_err.err, &raw_reply);
  }
  MessagePtr reply(raw_reply);
  if (ret < 0) {
    if (error) {
      *error = bus_err.Message(ret);
    }
    return false;
  }
  return true;
}

bool DbusClient::ReloadAsrBackend(std::string* error) {
  return CallSyncMethod(vinput::dbus::kMethodReloadAsrBackend, nullptr, error);
}

bool DbusClient::StartClient(const std::string& client_id, std::string* error) {
  return CallSyncMethod(vinput::dbus::kMethodStartClient, &client_id, error);
}

bool DbusClient::StopClient(const std::string& client_id, std::string* error) {
  return CallSyncMethod(vinput::dbus::kMethodStopClient, &client_id, error);
}

void DbusClient::QueryClientStatuses() {
  if (!Connect()) {
    return;
  }
  client_statuses_call_slot_.reset();

  sd_bus_message* raw_msg = nullptr;
  int ret = sd_bus_message_new_method_call(bus_.get(), &raw_msg, vinput::dbus::kBusName,
                                           vinput::dbus::kObjectPath, vinput::dbus::kInterface,
                                           vinput::dbus::kMethodGetClientStatuses);
  MessagePtr msg(raw_msg);
  if (ret >= 0) {
    sd_bus_slot* raw_slot = nullptr;
    ret = sd_bus_call_async(bus_.get(), &raw_slot, msg.get(), &DbusClient::OnGetClientStatusesReply,
                            this, kDbusTimeoutUsec);
    if (ret >= 0) {
      client_statuses_call_slot_.reset(raw_slot);
    }
  }
}

bool DbusClient::GetClientStatuses(std::vector<vinput::dbus::ClientStatus>* statuses) {
  if (!statuses || !Connect()) {
    return false;
  }
  sd_bus_message* raw_msg = nullptr;
  int ret = sd_bus_message_new_method_call(bus_.get(), &raw_msg, vinput::dbus::kBusName,
                                           vinput::dbus::kObjectPath, vinput::dbus::kInterface,
                                           vinput::dbus::kMethodGetClientStatuses);
  MessagePtr msg(raw_msg);
  ScopedBusError bus_err;
  sd_bus_message* raw_reply = nullptr;
  if (ret >= 0) {
    ret = sd_bus_call(bus_.get(), msg.get(), kDbusTimeoutUsec, &bus_err.err, &raw_reply);
  }
  MessagePtr reply(raw_reply);
  if (ret < 0 || !reply) {
    return false;
  }
  return ParseClientStatusesMessage(reply.get(), statuses);
}

void DbusClient::StartRecording() {
  SendActionCall(vinput::dbus::kMethodStartRecording, nullptr);
}

void DbusClient::StartCommandRecording(const std::string& selected_text) {
  SendActionCall(vinput::dbus::kMethodStartCommandRecording, [&](sd_bus_message* msg) {
    return sd_bus_message_append(msg, "s", selected_text.c_str());
  });
}

void DbusClient::StopRecording(const std::string& scene_id) {
  const std::uint64_t expected_token = current_session_token_;
  SendActionCall(vinput::dbus::kMethodStopRecording, [&, expected_token](sd_bus_message* msg) {
    return sd_bus_message_append(msg, "st", scene_id.c_str(), expected_token);
  });
}

void DbusClient::CancelOperation(bool commit_raw_text) {
  const std::uint64_t expected_token = current_session_token_;
  SendActionCall(vinput::dbus::kMethodCancelOperation, [&, expected_token](sd_bus_message* msg) {
    return sd_bus_message_append(msg, "bt", commit_raw_text ? 1 : 0, expected_token);
  });
}

void DbusClient::QueryStatus() {
  pending_status_query_epoch_ = status_epoch_;
  if (!Connect()) {
    return;
  }
  status_call_slot_.reset();

  sd_bus_message* raw_msg = nullptr;
  int ret = sd_bus_message_new_method_call(bus_.get(), &raw_msg, vinput::dbus::kBusName,
                                           vinput::dbus::kObjectPath, vinput::dbus::kInterface,
                                           vinput::dbus::kMethodGetStatus);
  MessagePtr msg(raw_msg);
  if (ret >= 0) {
    sd_bus_slot* raw_slot = nullptr;
    ret = sd_bus_call_async(bus_.get(), &raw_slot, msg.get(), &DbusClient::OnGetStatusReply, this,
                            kDbusTimeoutUsec);
    if (ret >= 0) {
      status_call_slot_.reset(raw_slot);
    }
  }
  if (ret < 0) {
    ReportError(std::strerror(-ret));
  }
}

int DbusClient::OnStatusChangedSignal(sd_bus_message* m, void* userdata,
                                      sd_bus_error* /*ret_error*/) {
  auto* self = static_cast<DbusClient*>(userdata);
  if (!self) {
    return 0;
  }
  ++self->status_epoch_;
  const auto [status_str, token] = ReadStatusAndToken(m);
  self->current_session_token_ = token;
  if (self->callbacks_.on_status_changed) {
    self->callbacks_.on_status_changed(vinput::dbus::StringToStatus(status_str));
  }
  return 0;
}

int DbusClient::OnRecognitionPartialSignal(sd_bus_message* m, void* userdata,
                                           sd_bus_error* /*ret_error*/) {
  auto* self = static_cast<DbusClient*>(userdata);
  if (self && self->callbacks_.on_recognition_partial) {
    self->callbacks_.on_recognition_partial(ReadSingleString(m));
  }
  return 0;
}

int DbusClient::OnRecognitionResultSignal(sd_bus_message* m, void* userdata,
                                          sd_bus_error* /*ret_error*/) {
  auto* self = static_cast<DbusClient*>(userdata);
  if (self && self->callbacks_.on_recognition_result) {
    self->callbacks_.on_recognition_result(ReadSingleString(m));
  }
  return 0;
}

int DbusClient::OnAsyncCallReply(sd_bus_message* m, void* userdata, sd_bus_error* /*ret_error*/) {
  auto* self = static_cast<DbusClient*>(userdata);
  if (!self) {
    return 0;
  }
  self->action_call_slot_.reset();
  if (sd_bus_message_is_method_error(m, nullptr) > 0) {
    self->ReportError(ExtractBusError(m));
    return 0;
  }
  uint64_t token = 0;
  if (sd_bus_message_has_signature(m, "t") > 0 && sd_bus_message_read(m, "t", &token) >= 0 &&
      token != 0) {
    self->current_session_token_ = token;
  }
  return 0;
}

int DbusClient::OnGetStatusReply(sd_bus_message* m, void* userdata, sd_bus_error* /*ret_error*/) {
  auto* self = static_cast<DbusClient*>(userdata);
  if (!self) {
    return 0;
  }
  self->status_call_slot_.reset();
  if (self->pending_status_query_epoch_ != self->status_epoch_) {
    return 0;
  }
  if (sd_bus_message_is_method_error(m, nullptr) > 0) {
    self->ReportError(ExtractBusError(m));
    return 0;
  }
  const auto [status_str, token] = ReadStatusAndToken(m);
  self->current_session_token_ = token;
  if (self->callbacks_.on_status_changed) {
    self->callbacks_.on_status_changed(vinput::dbus::StringToStatus(status_str));
  }
  return 0;
}

int DbusClient::OnGetClientStatusesReply(sd_bus_message* m, void* userdata,
                                         sd_bus_error* /*ret_error*/) {
  auto* self = static_cast<DbusClient*>(userdata);
  if (!self) {
    return 0;
  }
  self->client_statuses_call_slot_.reset();
  if (sd_bus_message_is_method_error(m, nullptr) > 0) {
    return 0;
  }
  std::vector<vinput::dbus::ClientStatus> statuses;
  if (ParseClientStatusesMessage(m, &statuses) && self->callbacks_.on_client_statuses) {
    self->callbacks_.on_client_statuses(statuses);
  }
  return 0;
}

void DbusClient::ReportError(const std::string& message) const {
  if (callbacks_.on_error) {
    callbacks_.on_error(message);
  }
}

} // namespace vinput::fcitx4
