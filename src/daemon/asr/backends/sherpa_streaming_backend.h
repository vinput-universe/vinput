#pragma once

#include <memory>
#include <sherpa-onnx/c-api/c-api.h>
#include <string>
#include <vector>

#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/notify/notification_bridge.h"

#include "daemon/asr/asr_config.h"
#include "daemon/asr/local_asr_model_loader.h"
#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/sherpa_config_helpers.h"

namespace vinput::daemon::asr {

// Own metadata strings, hotwords buffers, and references borrowed by the C config.
struct StreamingRecognizerConfigContext {
  SherpaCommonConfigStrings common;
  std::string hotwords_buf;
  std::string normalized_transducer_hotwords;
  std::vector<std::string> hotword_warnings;
  bool use_hotwords_buf = false;
};

[[nodiscard]] bool ConfigureStreamingRecognizerConfig(const ModelInfo& info,
                                                      const AsrConfig& asr_config,
                                                      const std::string& tokens_buf,
                                                      StreamingRecognizerConfigContext& ctx,
                                                      SherpaOnnxOnlineRecognizerConfig& config,
                                                      std::string* error);

std::unique_ptr<AsrBackend>
CreateSherpaStreamingBackend(const LocalAsrProvider& provider, LocalAsrModelContext context,
                             std::string* error,
                             vinput::notify::NotificationSink notification_sink = {});

} // namespace vinput::daemon::asr
