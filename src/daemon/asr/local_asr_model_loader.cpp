#include "daemon/asr/local_asr_model_loader.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fmt/printf.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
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
#include "common/utils/unique_fd.h"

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

// Validates one required transducer role. The descriptor is opened once with
// O_RDONLY|O_NONBLOCK|O_CLOEXEC and the same descriptor is fstat'd, so a path
// replacement between a separate status() probe and a blocking stream open can
// never wedge initialization on a writerless FIFO: a replaced non-regular
// target is rejected and a blocking regression fails the writerless-FIFO test.
vinput::Expected<void> CheckTransducerRole(const ModelInfo& info, std::string_view role) {
  const std::string role_name = std::string(role);
  const std::string& path = info.File(role_name);
  if (path.empty()) {
    return vinput::UnexpectedError("vinput-model.json missing required role: " + info.family + "." +
                                   role_name);
  }
  const vinput::file::UniqueFd fd(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
  if (!fd) {
    const int open_error = errno;
    if (open_error == ENOENT) {
      return vinput::UnexpectedError(role_name + " file not found: " + path);
    }
    if (open_error == EACCES) {
      return vinput::UnexpectedError(role_name + " file is not readable: " + path);
    }
    return vinput::UnexpectedError("failed to open " + role_name + " file '" + path +
                                   "': " + std::strerror(open_error));
  }
  struct stat file_stat{};
  if (::fstat(fd.Get(), &file_stat) != 0) {
    return vinput::UnexpectedError("failed to inspect " + role_name + " file '" + path +
                                   "': " + std::strerror(errno));
  }
  if (!S_ISREG(file_stat.st_mode)) {
    return vinput::UnexpectedError(role_name + " file is not a regular file: " + path);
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
    return FormatProviderCheckFailure(provider, std::move(model_info).error());
  }

  if (const auto roles = CheckTransducerRoles(*model_info); !roles) {
    std::string message = fmt::sprintf(_("Local ASR model check failed for provider '%s'."),
                                       vinput::registry::LoadCachedTitle(provider.id));
    message += "\n";
    message += roles.error();
    return vinput::UnexpectedError(std::move(message));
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
