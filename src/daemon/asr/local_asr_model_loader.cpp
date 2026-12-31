#include "daemon/asr/local_asr_model_loader.h"

#include <fmt/printf.h>
#include <span>
#include <string>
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

namespace vinput::daemon::asr {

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
  const std::string body =
      warnings.size() == 1
          ? warnings.front()
          : fmt::sprintf(_("%zu hotwords cannot be fully encoded by the current BPE vocabulary and "
                           "will partially map to <unk>. Check daemon logs for details."),
                         warnings.size());
  notification_sink(vinput::daemon::notify::MakeDaemonWarningNotification(body));
}

} // namespace vinput::daemon::asr
