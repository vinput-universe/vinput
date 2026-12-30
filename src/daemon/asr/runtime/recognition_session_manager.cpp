#include "daemon/asr/runtime/recognition_session_manager.h"

#include <chrono>
#include <cstddef>
#include <exception>
#include <functional>
#include <glaze/json/json_t.hpp>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/i18n.h"
#include "common/json/json_access.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/debug_log.h"
#include "common/utils/time_utils.h"

#include "daemon/asr/runtime/async_recognition_session.h"
#include "daemon/asr/runtime/backend_factory.h"
#include "daemon/asr/runtime/recognition_contract.h"

namespace vinput::daemon::asr {

namespace {

std::unique_ptr<RecognitionSession> WrapChunkedSession(std::unique_ptr<RecognitionSession> session,
                                                       std::shared_ptr<AsrBackend> backend,
                                                       const std::function<void()>& wake_callback) {
  // Continuous captions can emit a single 15 s segment (240000 samples) that is
  // pushed in one burst, so the queue must hold more than the default 10 s.
  auto async_session = std::make_unique<AsyncRecognitionSession>(
      std::move(session), std::size_t{16000} * 16, std::move(backend));
  if (wake_callback) {
    async_session->SetWakeCallback(wake_callback);
  }
  return async_session;
}

bool ShouldDisableAsr(const CoreConfig& config, std::string* reason) {
  const AsrProvider* provider = CoreConfigView(config).ActiveAsrProvider();
  if (provider == nullptr) {
    if (reason != nullptr) {
      *reason = _("No active ASR provider configured.");
    }
    return true;
  }

  return false;
}

std::string BuildRuntimeSignature(const CoreConfig& config, bool detailed = false) {
  glz::json_t j = glz::json_t(glz::json_t::object_t{});
  j["active_provider"] = config.asr.activeProvider;

  const AsrProvider* provider = CoreConfigView(config).ActiveAsrProvider();
  if (provider == nullptr) {
    return vinput::json::ToText(j);
  }

  glz::json_t provider_json = glz::json_t(glz::json_t::object_t{});
  provider_json["id"] = AsrProviderId(*provider);
  provider_json["type"] = std::string(AsrProviderType(*provider));
  provider_json["timeout_ms"] = AsrProviderTimeoutMs(*provider);

  if (const auto* local = std::get_if<LocalAsrProvider>(provider)) {
    provider_json["model"] = local->model;
    provider_json["hotwords_file"] = local->hotwordsFile;
    provider_json["vad_enabled"] = config.asr.vad.enabled;
    if (detailed) {
      provider_json["vad_threshold"] = config.asr.vad.threshold;
      provider_json["vad_min_speech_duration"] = config.asr.vad.minSpeechDuration;
      provider_json["vad_min_silence_duration"] = config.asr.vad.minSilenceDuration;
      provider_json["vad_speech_pad_ms"] = config.asr.vad.speechPadMs;
    }
    provider_json["non_streaming_preview_enabled"] = config.preview.nonStreaming.enabled;
    provider_json["non_streaming_preview_interval_ms"] = config.preview.nonStreaming.intervalMs;
    provider_json["non_streaming_preview_window_secs"] = config.preview.nonStreaming.windowSecs;
  } else if (const auto* command = std::get_if<CommandAsrProvider>(provider)) {
    provider_json["command"] = command->command;
    provider_json["args"] = vinput::json::FromStrings(command->args);
    provider_json["env"] = vinput::json::FromStringMap(command->env);
  }

  j["provider"] = std::move(provider_json);
  return vinput::json::ToText(j);
}

std::string ResolveBackendNotReadyError(std::string_view last_error, bool reload_in_progress) {
  if (!last_error.empty()) {
    return std::string(last_error);
  }
  if (reload_in_progress) {
    return {_("ASR backend is still loading. Please try again in a moment.")};
  }
  return _("ASR backend is not ready.");
}

std::unique_ptr<RecognitionSession> OpenSession(const std::shared_ptr<AsrBackend>& backend,
                                                BackendDescriptor* descriptor, std::string* error,
                                                const std::function<void()>& wake_callback) {
  const auto info = backend->Describe();
  if (descriptor != nullptr) {
    *descriptor = info;
  }
  auto session = backend->CreateSession(error);
  if (session && info.capabilities.audio_delivery_mode == AudioDeliveryMode::Chunked) {
    return WrapChunkedSession(std::move(session), backend, wake_callback);
  }
  return session;
}

} // namespace

RecognitionSessionManager::RecognitionSessionManager(
    vinput::notify::NotificationBridge* notification_bridge,
    vinput::notify::NotificationSink daemon_notification_sink)
    : notification_bridge_(notification_bridge),
      daemon_notification_sink_(std::move(daemon_notification_sink)) {}

RecognitionSessionManager::~RecognitionSessionManager() {
  Shutdown();
}

bool RecognitionSessionManager::Initialize(const CoreConfig& settings,
                                           std::string* disabled_reason) {
  std::string disabled_state_reason;
  if (ShouldDisableAsr(settings, &disabled_state_reason)) {
    const std::scoped_lock lock(state_mutex_);
    ApplyDisabledStateLocked();
    if (disabled_reason != nullptr) {
      *disabled_reason = std::move(disabled_state_reason);
    }
    return false;
  }

  PreparedBackend prepared;
  std::string error;
  if (!CreatePreparedBackend(settings, &prepared, &error, notification_bridge_,
                             daemon_notification_sink_)) {
    {
      const std::scoped_lock lock(state_mutex_);
      ResetEffectiveBackendLocked();
      target_backend_signature_.clear();
      last_reload_error_ = error;
    }
    if (disabled_reason != nullptr) {
      *disabled_reason = error;
    }
    return false;
  }

  if (!ActivatePreparedBackend(std::move(prepared), &error)) {
    if (disabled_reason != nullptr) {
      *disabled_reason = error;
    }
    return false;
  }

  EnsureReloadWorkerStarted();
  if (disabled_reason != nullptr) {
    disabled_reason->clear();
  }
  return true;
}

bool RecognitionSessionManager::SynchronizeBackend(const CoreConfig& settings, std::string* error) {
  std::string disabled_reason;
  if (ShouldDisableAsr(settings, &disabled_reason)) {
    const std::scoped_lock lock(state_mutex_);
    ApplyDisabledStateLocked();
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  EnsureReloadWorkerStarted();

  const std::string signature = BuildRuntimeSignature(settings);
  const CoreConfigView view(settings);
  {
    const std::scoped_lock lock(state_mutex_);
    if (effective_backend_.has_value() && effective_backend_->backend &&
        effective_backend_->signature == signature && !reload_in_progress_) {
      const AsrProvider* provider = view.ActiveAsrProvider();
      target_provider_id_ = provider != nullptr ? AsrProviderId(*provider) : std::string{};
      target_model_id_ = view.PreferredLocalModel();
      target_backend_signature_ = signature;
      last_reload_error_.clear();
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }

    pending_settings_ = settings;
    const AsrProvider* provider = view.ActiveAsrProvider();
    target_provider_id_ = provider != nullptr ? AsrProviderId(*provider) : std::string{};
    target_model_id_ = view.PreferredLocalModel();
    target_backend_signature_ = signature;
    reload_requested_ = true;
    last_reload_error_.clear();
    VLOG_DEBUG("queue ASR backend reload provider={} model={} signature={}",
               target_provider_id_.empty() ? "(none)" : target_provider_id_,
               target_model_id_.empty() ? "(none)" : target_model_id_, target_backend_signature_);
  }

  reload_cv_.notify_one();
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

std::unique_ptr<RecognitionSession>
RecognitionSessionManager::CreateSession(const CoreConfig& settings, BackendDescriptor* descriptor,
                                         std::string* error,
                                         const std::function<void()>& wake_callback) {
  (void)settings;
  std::shared_ptr<AsrBackend> backend;
  {
    const std::scoped_lock lock(state_mutex_);
    if (!effective_backend_ || !effective_backend_->backend) {
      if (error != nullptr) {
        *error = ResolveBackendNotReadyError(last_reload_error_, reload_in_progress_);
      }
      return nullptr;
    }
    backend = effective_backend_->backend;
  }
  auto session = OpenSession(backend, descriptor, error, wake_callback);
  if (session && error != nullptr) {
    error->clear();
  }
  return session;
}

std::shared_ptr<RecognitionSessionManager::Binding>
RecognitionSessionManager::BindBackend(CoreConfig settings) {
  const auto signature = BuildRuntimeSignature(settings, /*detailed=*/true);
  const std::scoped_lock lock(state_mutex_);
  std::erase_if(bindings_, [](const auto& item) { return item.second.expired(); });
  auto& slot = bindings_[signature];
  if (auto existing = slot.lock()) {
    return existing;
  }

  std::shared_ptr<AsrBackend> backend;
  std::function<std::shared_ptr<AsrBackend>(std::string*)> load;
  if (effective_backend_ && effective_backend_->binding_signature == signature) {
    backend = effective_backend_->backend;
  } else {
    load = [settings = std::move(settings), bridge = notification_bridge_,
            sink = daemon_notification_sink_](std::string* error) {
      PreparedBackend prepared;
      if (!CreatePreparedBackend(settings, &prepared, error, bridge, sink)) {
        return std::shared_ptr<AsrBackend>{};
      }
      return prepared.backend;
    };
  }
  auto binding = std::shared_ptr<Binding>(new Binding(std::move(load), std::move(backend)));
  slot = binding;
  return binding;
}

RecognitionSessionManager::Binding::Binding(
    std::function<std::shared_ptr<AsrBackend>(std::string*)> load,
    std::shared_ptr<AsrBackend> backend)
    : load_(std::move(load)), backend_(std::move(backend)) {}

bool RecognitionSessionManager::Binding::Prepare(std::string* error) {
  std::call_once(once_, [this] {
    if (backend_) {
      return;
    }
    try {
      backend_ = load_(&error_);
    } catch (const std::exception& e) {
      error_ = e.what();
    } catch (...) {
      error_ = _("Unknown error during processing.");
    }
  });
  if (error != nullptr) {
    *error = error_;
  }
  return backend_ != nullptr;
}

std::unique_ptr<RecognitionSession>
RecognitionSessionManager::Binding::CreateSession(BackendDescriptor* descriptor, std::string* error,
                                                  const std::function<void()>& wake_callback) {
  if (!Prepare(error)) {
    return nullptr;
  }
  auto session = OpenSession(backend_, descriptor, error, wake_callback);
  if (session && error != nullptr) {
    error->clear();
  }
  return session;
}

RecognitionSessionManager::ReloadSnapshot RecognitionSessionManager::GetReloadSnapshot() const {
  const std::scoped_lock lock(state_mutex_);
  return ReloadSnapshot{
      .target_provider_id = target_provider_id_,
      .target_model_id = target_model_id_,
      .effective_provider_id =
          effective_backend_.has_value() ? effective_backend_->provider_id : std::string{},
      .effective_model_id =
          effective_backend_.has_value() ? effective_backend_->model_id : std::string{},
      .target_signature = target_backend_signature_,
      .effective_signature =
          effective_backend_.has_value() ? effective_backend_->signature : std::string{},
      .last_error = last_reload_error_,
      .reload_in_progress = reload_in_progress_,
      .has_effective_backend =
          effective_backend_.has_value() && effective_backend_->backend != nullptr,
  };
}

void RecognitionSessionManager::SetReloadResultCallback(
    std::function<void(bool success, const std::string& message)> callback) {
  const std::scoped_lock lock(state_mutex_);
  reload_result_callback_ = std::move(callback);
}

void RecognitionSessionManager::Shutdown() {
  {
    const std::scoped_lock lock(state_mutex_);
    reload_worker_running_ = false;
    reload_requested_ = false;
  }
  reload_cv_.notify_all();
  if (reload_worker_.joinable()) {
    reload_worker_.join();
  }

  const std::scoped_lock lock(state_mutex_);
  ResetEffectiveBackendLocked();
  bindings_.clear();
  target_provider_id_.clear();
  target_model_id_.clear();
  target_backend_signature_.clear();
  last_reload_error_.clear();
}

bool RecognitionSessionManager::CreatePreparedBackend(
    const CoreConfig& settings, PreparedBackend* prepared, std::string* error,
    vinput::notify::NotificationBridge* notification_bridge,
    vinput::notify::NotificationSink daemon_notification_sink) {
  if (prepared == nullptr) {
    if (error != nullptr) {
      *error = _("Prepared backend output is not available.");
    }
    return false;
  }

  const auto prepare_started_at = std::chrono::steady_clock::now();
  std::string create_error;
  auto backend =
      std::shared_ptr<AsrBackend>(CreateBackend(settings, &create_error, notification_bridge,
                                                std::move(daemon_notification_sink))
                                      .release());
  if (!backend) {
    if (error != nullptr) {
      *error = std::move(create_error);
    }
    return false;
  }

  const BackendDescriptor descriptor = backend->Describe();
  VLOG_DEBUG("ASR provider={} type={} backend={}", descriptor.provider_id, descriptor.provider_type,
             descriptor.backend_id);

  // Force backend preparation during startup so recording does not become the
  // hidden fallback path for expensive model load. Warmup() performs
  // session-independent preparation (local model/VAD load); the external
  // streaming backend intentionally keeps it a no-op and starts its subprocess
  // inside CreateSession(), overlapping the microphone wake window (Issue #709).
  std::string warmup_error;
  if (!backend->Warmup(&warmup_error)) {
    if (error != nullptr) {
      *error = std::move(warmup_error);
    }
    return false;
  }
  const auto prepare_elapsed_ms = vinput::time::MillisecondsSince(prepare_started_at);
  VLOG_DEBUG("ASR backend prepared and warmed up in {} ms", prepare_elapsed_ms);

  prepared->backend = std::move(backend);
  prepared->provider_id = descriptor.provider_id;
  prepared->model_id = CoreConfigView(settings).PreferredLocalModel();
  prepared->signature = BuildRuntimeSignature(settings);
  prepared->binding_signature = BuildRuntimeSignature(settings, /*detailed=*/true);
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

void RecognitionSessionManager::ApplyPreparedBackendLocked(PreparedBackend prepared,
                                                           bool sync_targets) {
  if (sync_targets) {
    target_provider_id_ = prepared.provider_id;
    target_model_id_ = prepared.model_id;
    target_backend_signature_ = prepared.signature;
  }
  effective_backend_ = std::move(prepared);
  last_reload_error_.clear();
}

bool RecognitionSessionManager::ActivatePreparedBackend(PreparedBackend prepared,
                                                        std::string* error) {
  if (!prepared.backend) {
    if (error != nullptr) {
      *error = _("Prepared backend is empty.");
    }
    return false;
  }

  {
    const std::scoped_lock lock(state_mutex_);
    ApplyPreparedBackendLocked(std::move(prepared), /*sync_targets=*/true);
  }

  if (error != nullptr) {
    error->clear();
  }
  return true;
}

bool RecognitionSessionManager::CreatePreparedBackendForReload(
    const CoreConfig& settings, const std::string& signature, PreparedBackend* prepared,
    std::string* error, vinput::notify::NotificationBridge* notification_bridge,
    vinput::notify::NotificationSink daemon_notification_sink) {
  if (!CreatePreparedBackend(settings, prepared, error, notification_bridge,
                             std::move(daemon_notification_sink))) {
    return false;
  }
  prepared->signature = signature;
  return true;
}

void RecognitionSessionManager::EnsureReloadWorkerStarted() {
  const std::scoped_lock lock(state_mutex_);
  if (reload_worker_running_) {
    return;
  }
  reload_worker_running_ = true;
  reload_worker_ = std::thread([this]() { ReloadWorkerMain(); });
}

void RecognitionSessionManager::ReloadWorkerMain() {
  while (true) {
    CoreConfig settings;
    std::string signature;
    vinput::notify::NotificationBridge* bridge = nullptr;
    vinput::notify::NotificationSink daemon_sink;
    {
      std::unique_lock<std::mutex> lock(state_mutex_);
      reload_cv_.wait(lock, [&]() { return reload_requested_ || !reload_worker_running_; });
      if (!reload_worker_running_) {
        break;
      }

      settings = pending_settings_;
      signature = target_backend_signature_;
      bridge = notification_bridge_;
      daemon_sink = daemon_notification_sink_;
      reload_requested_ = false;
      reload_in_progress_ = true;
    }

    PreparedBackend prepared;
    std::string error;
    const auto reload_started_at = std::chrono::steady_clock::now();
    VLOG_DEBUG("ASR backend reload worker started");
    const bool ok = CreatePreparedBackendForReload(settings, signature, &prepared, &error, bridge,
                                                   std::move(daemon_sink));
    const auto reload_elapsed_ms = vinput::time::MillisecondsSince(reload_started_at);

    if (ok) {
      {
        const std::scoped_lock lock(state_mutex_);
        ApplyPreparedBackendLocked(std::move(prepared), /*sync_targets=*/false);
        reload_in_progress_ = false;
      }
      VLOG_DEBUG("ASR backend reload applied asynchronously in {} ms", reload_elapsed_ms);
      NotifyReloadResult(true, {});
      continue;
    }

    {
      const std::scoped_lock lock(state_mutex_);
      last_reload_error_ = error;
      reload_in_progress_ = false;
    }
    VLOG_ERROR("async ASR backend reload failed after {} ms: {}", reload_elapsed_ms, error);
    NotifyReloadResult(false, error);
  }
}

void RecognitionSessionManager::ResetEffectiveBackendLocked() {
  effective_backend_.reset();
}

void RecognitionSessionManager::ApplyDisabledStateLocked() {
  pending_settings_ = {};
  target_provider_id_.clear();
  target_model_id_.clear();
  target_backend_signature_.clear();
  last_reload_error_.clear();
  reload_requested_ = false;
  reload_in_progress_ = false;
  ResetEffectiveBackendLocked();
}

void RecognitionSessionManager::NotifyReloadResult(bool success, const std::string& message) {
  std::function<void(bool, const std::string&)> callback;
  {
    const std::scoped_lock lock(state_mutex_);
    callback = reload_result_callback_;
  }
  if (callback) {
    callback(success, message);
  }
}

} // namespace vinput::daemon::asr
