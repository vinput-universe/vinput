#include "daemon/asr/local_asr_model_loader.h"

#include <filesystem>
#include <fmt/printf.h>
#include <span>
#include <string>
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
#include "common/utils/file_utils.h"

#include "daemon/notify/desktop_notification_sender.h"

namespace vinput::daemon::asr {

namespace {

vinput::Expected<std::string> ReadStreamingTokensSnapshot(const std::string& tokens_path) {
  std::error_code ec;
  const auto sz = std::filesystem::file_size(tokens_path, ec);
  if (!ec && sz > vinput::asr::kMaxStreamingTokenFileBytes) {
    return vinput::UnexpectedError("tokens file exceeds 256 MiB limit: " + tokens_path);
  }
  auto snapshot =
      vinput::file::ReadTextFile(tokens_path, vinput::asr::kMaxStreamingTokenFileBytes + 1);
  if (!snapshot) {
    return vinput::UnexpectedError("failed to read tokens file: " + tokens_path);
  }
  if (snapshot->size() > vinput::asr::kMaxStreamingTokenFileBytes) {
    return vinput::UnexpectedError("tokens file exceeds 256 MiB limit: " + tokens_path);
  }
  if (snapshot->empty()) {
    return vinput::UnexpectedError("tokens file is empty: " + tokens_path);
  }
  return snapshot;
}

vinput::UnexpectedError FormatProviderCheckFailure(const LocalAsrProvider& provider,
                                                   std::string detail) {
  std::string message = fmt::sprintf(_("Local ASR model check failed for provider '%s'."),
                                     vinput::registry::LoadCachedTitle(provider.id));
  message += "\n";
  message += std::move(detail);
  return vinput::UnexpectedError(std::move(message));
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
    return FormatProviderCheckFailure(provider, std::move(model_info).error());
  }

  LocalAsrModelContext context;
  if (model_info->backend == "sherpa-streaming") {
    auto snapshot = ReadStreamingTokensSnapshot(model_info->File("tokens"));
    if (!snapshot) {
      return FormatProviderCheckFailure(provider, std::move(snapshot).error());
    }
    context.tokens_buf = std::move(*snapshot);
  }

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
