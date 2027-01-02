#include "daemon/asr/local_asr_model_loader.h"

#include <algorithm>
#include <cstddef>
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
#include "common/utils/string_utils.h"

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

vinput::Unexpected<> FormatProviderCheckFailure(const LocalAsrProvider& provider,
                                                const std::string& detail) {
  std::string message = fmt::sprintf(_("Local ASR model check failed for provider '%s'."),
                                     vinput::registry::LoadCachedTitle(provider.id));
  message += "\n";
  message += detail;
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
                            const vinput::notify::NotificationSink& notification_sink,
                            std::size_t total_warnings) {
  if (warnings.empty() && total_warnings == 0) {
    return;
  }
  const std::size_t total_count = std::max(total_warnings, warnings.size());

  VLOG_WARN("Local ASR hotwords disabled ({} warning(s)); recognition will continue without "
            "hotwords. Check hotwords file, model hotword support/resources, or temporary file "
            "errors; enable debug logging for line details.",
            total_count);

  const std::size_t detail_limit = std::min(warnings.size(), kMaxLocalAsrLoggedWarnings);
  for (std::size_t i = 0; i < detail_limit; ++i) {
    VLOG_DEBUG("local ASR hotword diagnostic [{}/{}]: {}", i + 1, total_count,
               vinput::str::TruncateUtf8(warnings[i], kMaxLocalAsrWarningBytes));
  }
  if (total_count > detail_limit) {
    VLOG_DEBUG("... {} additional local ASR hotword diagnostic(s) omitted",
               total_count - detail_limit);
  }

  if (!notification_sink) {
    return;
  }

  std::string body =
      (total_count == 1)
          ? std::string(_("Local ASR hotwords are disabled (1 issue found). Recognition will "
                          "continue without hotwords. Check the hotwords file, model hotword "
                          "support/resources, or temporary file errors; inspect daemon debug logs "
                          "for details."))
          : fmt::sprintf(_("Local ASR hotwords are disabled (%zu issues found). Recognition will "
                           "continue without hotwords. Check the hotwords file, model hotword "
                           "support/resources, or temporary file errors; inspect daemon debug logs "
                           "for details."),
                         total_count);
  body = vinput::str::TruncateUtf8(body, kMaxLocalAsrNotificationBytes);
  notification_sink(vinput::daemon::notify::MakeDaemonWarningNotification(std::move(body)));
}

} // namespace vinput::daemon::asr
