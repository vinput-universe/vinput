#pragma once

#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

#include "common/config/core_config_types.h"
#include "common/notify/notification_bridge.h"

#include "daemon/asr/runtime/recognition_contract.h"

namespace vinput::daemon::asr {

struct RecognitionRunResult {
  bool available = false;
  bool ok = true;
  std::string text;
  std::string error;
};

class RecognitionSessionManager {
public:
  struct ReloadSnapshot {
    std::string target_provider_id;
    std::string target_model_id;
    std::string effective_provider_id;
    std::string effective_model_id;
    std::string target_signature;
    std::string effective_signature;
    std::string last_error;
    bool reload_in_progress = false;
    bool has_effective_backend = false;
  };

  explicit RecognitionSessionManager(
      vinput::notify::NotificationBridge* notification_bridge = nullptr,
      vinput::notify::NotificationSink daemon_notification_sink = {});
  ~RecognitionSessionManager();

  RecognitionSessionManager(const RecognitionSessionManager&) = delete;
  RecognitionSessionManager& operator=(const RecognitionSessionManager&) = delete;
  RecognitionSessionManager(RecognitionSessionManager&&) = delete;
  RecognitionSessionManager& operator=(RecognitionSessionManager&&) = delete;

  bool Initialize(const CoreConfig& settings, std::string* disabled_reason);
  bool SynchronizeBackend(const CoreConfig& settings, std::string* error);
  // Creates a session from the active backend. Backends in Chunked delivery
  // mode come back pre-wrapped in AsyncRecognitionSession, whose worker thread
  // keeps the owning backend alive and signals wake_callback on every event
  // batch (Issue #709). Buffered backends return direct self-contained sessions.
  std::unique_ptr<RecognitionSession>
  CreateSession(const CoreConfig& settings, BackendDescriptor* descriptor, std::string* error,
                const std::function<void()>& wake_callback = {});
  // Each explicit start holds a binding. The first worker prepares it, and
  // overlapping starts with the same runtime signature share that work.
  class Binding {
  public:
    bool Prepare(std::string* error);
    std::unique_ptr<RecognitionSession>
    CreateSession(BackendDescriptor* descriptor, std::string* error,
                  const std::function<void()>& wake_callback = {});

  private:
    friend class RecognitionSessionManager;
    Binding(std::function<std::shared_ptr<AsrBackend>(std::string*)> load,
            std::shared_ptr<AsrBackend> backend);
    std::once_flag once_;
    std::function<std::shared_ptr<AsrBackend>(std::string*)> load_;
    std::shared_ptr<AsrBackend> backend_;
    std::string error_;
  };

  [[nodiscard]] std::shared_ptr<Binding> BindBackend(CoreConfig settings);
  ReloadSnapshot GetReloadSnapshot() const;
  void
  SetReloadResultCallback(std::function<void(bool success, const std::string& message)> callback);
  void Shutdown();

private:
  struct PreparedBackend {
    std::shared_ptr<AsrBackend> backend;
    std::string provider_id;
    std::string model_id;
    std::string signature;
    std::string binding_signature;
  };

  static bool
  CreatePreparedBackend(const CoreConfig& settings, PreparedBackend* prepared, std::string* error,
                        vinput::notify::NotificationBridge* notification_bridge = nullptr,
                        vinput::notify::NotificationSink daemon_notification_sink = {});
  bool ActivatePreparedBackend(PreparedBackend prepared, std::string* error);
  static bool
  CreatePreparedBackendForReload(const CoreConfig& settings, const std::string& signature,
                                 PreparedBackend* prepared, std::string* error,
                                 vinput::notify::NotificationBridge* notification_bridge = nullptr,
                                 vinput::notify::NotificationSink daemon_notification_sink = {});
  void EnsureReloadWorkerStarted();
  void ReloadWorkerMain();
  void ApplyPreparedBackendLocked(PreparedBackend prepared, bool sync_targets);
  void ResetEffectiveBackendLocked();
  void ApplyDisabledStateLocked();
  void NotifyReloadResult(bool success, const std::string& message);

  mutable std::mutex state_mutex_;
  std::condition_variable reload_cv_;
  bool reload_worker_running_ = false;
  bool reload_requested_ = false;
  bool reload_in_progress_ = false;
  CoreConfig pending_settings_;
  std::string target_provider_id_;
  std::string target_model_id_;
  std::string target_backend_signature_;
  std::optional<PreparedBackend> effective_backend_;
  std::map<std::string, std::weak_ptr<Binding>> bindings_;
  std::string last_reload_error_;
  vinput::notify::NotificationBridge* notification_bridge_ = nullptr;
  vinput::notify::NotificationSink daemon_notification_sink_;
  std::thread reload_worker_;
  std::function<void(bool success, const std::string& message)> reload_result_callback_;
};

// A start owns its configuration snapshot even when other starts share the backend.
struct SelectedAsr {
  CoreConfig settings;
  std::shared_ptr<RecognitionSessionManager::Binding> binding;
};

} // namespace vinput::daemon::asr
