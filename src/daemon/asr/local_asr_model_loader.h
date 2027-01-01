#pragma once

#include <span>
#include <string>

#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/expected.h"

#include "daemon/asr/asr_config.h"

namespace vinput::daemon::asr {

// Parsed model metadata plus an AsrConfig pre-filled with the fields shared by
// every local sherpa-onnx backend (language hint and hotwords file). Backend
// factories only need to layer their VAD policy on top of asr_config.
struct LocalAsrModelContext {
  ModelInfo info;
  AsrConfig asr_config;
  // Streaming models keep one token-file snapshot for recognizer creation;
  // offline models retain their token-file path in info.
  std::string tokens_buf;
};

// Loads and validates the local model bound to a LocalAsrProvider, returning
// the parsed context on success or a diagnostic on failure.
[[nodiscard]] vinput::Expected<LocalAsrModelContext>
LoadLocalAsrModelContext(const CoreConfig& config, const LocalAsrProvider& provider);

// Logs every non-fatal local ASR warning and, when `notification_sink` is set,
// emits at most one daemon-native warning notification (summarizing when multiple
// warnings occurred so desktop popups remain restrained).
void NotifyLocalAsrWarnings(std::span<const std::string> warnings,
                            const vinput::notify::NotificationSink& notification_sink);

} // namespace vinput::daemon::asr
