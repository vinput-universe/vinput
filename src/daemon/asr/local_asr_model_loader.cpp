#include "daemon/asr/local_asr_model_loader.h"

#include <filesystem>
#include <fmt/printf.h>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/config/core_config_view.h"
#include "common/i18n.h"
#include "common/notify/notification_bridge.h"
#include "common/registry/registry_i18n.h"
#include "common/utils/debug_log.h"
#include "common/utils/expected.h"

#include "daemon/notify/desktop_notification_sender.h"

namespace fs = std::filesystem;

namespace vinput::daemon::asr {

namespace {

// Validates one required transducer role: resolved path, regular file, readable.
vinput::Expected<void> CheckTransducerRole(const ModelInfo& info, std::string_view role) {
  const std::string role_name = std::string(role);
  const std::string& path = info.File(role_name);
  if (path.empty()) {
    return vinput::UnexpectedError("vinput-model.json missing required role: " + info.family + "." +
                                   role_name);
  }
  std::error_code ec;
  const auto status = fs::status(path, ec);
  if (ec && status.type() != fs::file_type::not_found) {
    return vinput::UnexpectedError("failed to inspect " + role_name + " file '" + path +
                                   "': " + ec.message());
  }
  if (status.type() == fs::file_type::not_found) {
    return vinput::UnexpectedError(role_name + " file not found: " + path);
  }
  if (status.type() != fs::file_type::regular) {
    return vinput::UnexpectedError(role_name + " file is not a regular file: " + path);
  }
  std::ifstream probe(path);
  if (!probe.is_open()) {
    return vinput::UnexpectedError(role_name + " file is not readable: " + path);
  }
  return {};
}

// Public selection/inspection stays permissive; only supported daemon backends
// require the complete transducer trio before recognizer creation.
vinput::Expected<void> CheckTransducerRoles(const ModelInfo& info) {
  if (info.family != "transducer" && info.family != "nemo_transducer") {
    return {};
  }
  // Streaming sherpa-onnx only implements the plain transducer family.
  if (info.family == "nemo_transducer" && info.backend == "sherpa-streaming") {
    return {};
  }
  if (info.backend != "sherpa-offline" && info.backend != "sherpa-streaming" &&
      !info.backend.empty()) {
    return {};
  }
  for (const std::string_view role : {"encoder", "decoder", "joiner"}) {
    if (const auto checked = CheckTransducerRole(info, role); !checked) {
      return checked;
    }
  }
  return {};
}

} // namespace

vinput::Expected<LocalAsrModelContext> LoadLocalAsrModelContext(const CoreConfig& /*config*/,
                                                                const LocalAsrProvider& provider) {
  if (provider.model.empty()) {
    return vinput::UnexpectedError(
        fmt::sprintf(_("Local ASR model configuration is missing for provider '%s'."),
                     vinput::registry::LoadCachedTitle(provider.id)));
  }

  const ModelManager model_mgr(CoreConfigView::ModelBaseDir().string());
  auto model_info = model_mgr.Load(provider.model);
  if (!model_info) {
    std::string message = fmt::sprintf(_("Local ASR model check failed for provider '%s'."),
                                       vinput::registry::LoadCachedTitle(provider.id));
    message += "\n";
    message += std::move(model_info).error();
    return vinput::UnexpectedError(std::move(message));
  }

  if (const auto roles = CheckTransducerRoles(*model_info); !roles) {
    std::string message = fmt::sprintf(_("Local ASR model check failed for provider '%s'."),
                                       vinput::registry::LoadCachedTitle(provider.id));
    message += "\n";
    message += roles.error();
    return vinput::UnexpectedError(std::move(message));
  }

  LocalAsrModelContext context;
  context.asr_config.language = model_info->RuntimeLanguageHint();
  context.asr_config.hotwords_file = provider.hotwordsFile;
  context.info = std::move(*model_info);
  return context;
}

void NotifyLocalAsrWarnings(std::span<const std::string> warnings,
                            const vinput::notify::NotificationSink& notification_sink) {
  if (warnings.empty()) {
    return;
  }
  for (const std::string& warning : warnings) {
    VLOG_WARN("{}", warning);
  }
  if (!notification_sink) {
    return;
  }
  std::string body;
  for (const std::string& warning : warnings) {
    if (!body.empty()) {
      body += "\n";
    }
    body += warning;
  }
  notification_sink(vinput::daemon::notify::MakeDaemonWarningNotification(body));
}

} // namespace vinput::daemon::asr
