#pragma once

#include <cstddef>
#include <cstdint>
#include <sherpa-onnx/c-api/c-api.h>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/json/json_access.h"

#include "daemon/asr/sherpa_json_helpers.h"

namespace vinput::daemon::asr {

// Own the metadata strings whose addresses are placed in a sherpa C config.
// Resource paths are borrowed from ModelInfo.
struct SherpaCommonConfigStrings {
  std::string decoding_method;
  std::string provider;
  std::string explicit_model_type;
  std::string modeling_unit;
};

// Fill the recognizer settings shared by offline and streaming backends.
// Mode-specific fields (threads, tokens, endpoint, LM, CTC, HR) stay in callers.
template <typename Config>
void ApplyCommonSherpaConfig(const ModelInfo& info, SherpaCommonConfigStrings& strings,
                             Config& config, std::string_view default_modeling_unit = {}) {
  const auto& recognizer_cfg = info.recognizer_config;
  const auto& model_cfg = info.model_config;
  const auto& feat_cfg = vinput::json::Object(recognizer_cfg, "feat_config");

  config.feat_config.sample_rate = JsonInt(feat_cfg, "sample_rate", 16000);
  config.feat_config.feature_dim = JsonInt(feat_cfg, "feature_dim", 80);

  strings.decoding_method =
      vinput::json::String(recognizer_cfg, "decoding_method", "greedy_search");
  config.decoding_method = strings.decoding_method.c_str();
  config.max_active_paths = JsonInt(recognizer_cfg, "max_active_paths", 4);
  config.hotwords_score = JsonFloat(recognizer_cfg, "hotwords_score", 1.5F);
  config.blank_penalty = JsonFloat(recognizer_cfg, "blank_penalty", 0.0F);

  strings.provider = vinput::json::String(model_cfg, "provider", "cpu");
  config.model_config.provider = strings.provider.c_str();

  strings.explicit_model_type = vinput::json::String(model_cfg, "model_type");
  if (!strings.explicit_model_type.empty()) {
    config.model_config.model_type = strings.explicit_model_type.c_str();
  }

  if (const auto& path = info.File("bpe_vocab"); !path.empty()) {
    config.model_config.bpe_vocab = path.c_str();
  }
  strings.modeling_unit =
      vinput::json::String(model_cfg, "modeling_unit", std::string(default_modeling_unit));
  if (!strings.modeling_unit.empty()) {
    config.model_config.modeling_unit = strings.modeling_unit.c_str();
  }

  if (const auto& path = info.File("rule_fsts"); !path.empty()) {
    config.rule_fsts = path.c_str();
  }
  if (const auto& path = info.File("rule_fars"); !path.empty()) {
    config.rule_fars = path.c_str();
  }
}

// Point a streaming recognizer at the daemon-owned token snapshot and clear
// any tokens path so sherpa-onnx receives exactly one source. Returns false
// when the snapshot is empty or exceeds the supported limit.
[[nodiscard]] inline bool ApplyStreamingTokensConfig(const std::string& tokens_buf,
                                                     SherpaOnnxOnlineRecognizerConfig& config) {
  config.model_config.tokens = nullptr;
  config.model_config.tokens_buf = nullptr;
  config.model_config.tokens_buf_size = 0;
  if (tokens_buf.empty() || tokens_buf.size() > vinput::asr::kMaxStreamingTokenFileBytes) {
    return false;
  }
  config.model_config.tokens_buf = tokens_buf.c_str();
  config.model_config.tokens_buf_size = static_cast<int32_t>(tokens_buf.size());
  return true;
}

// BPE assets are only needed for contextual biasing. Disable that optional
// config when hotword validation failed so recognizer creation can continue.
template <typename Config> void ResetHotwordBiasingConfig(Config& config) {
  config.model_config.modeling_unit = "cjkchar";
  config.model_config.bpe_vocab = nullptr;
}

// Restores the pre-refactor hotword-warning fallback behavior: offline resets
// biasing on any warning for transducer families, while streaming resets on
// every hotword warning. An empty warning list never resets.
template <typename Config>
void ApplyHotwordWarningReset(const ModelInfo& info, std::span<const std::string> warnings,
                              bool streaming_backend, Config& config) {
  if (warnings.empty()) {
    return;
  }
  if (!streaming_backend && !vinput::asr::IsTransducerHotwordFamily(info.family)) {
    return;
  }
  ResetHotwordBiasingConfig(config);
}

struct TransducerHotwordPreparation {
  std::string hotwords;
  std::vector<std::string> warnings;
  std::size_t total_warnings = 0;
  bool use_inline_hotwords = false;
  bool enable_modified_beam_search = false;
  bool reset_biasing = false;
};

// Prepares transducer contextual-biasing hotwords from the configured file,
// model-bundled hotwords_file, or (for streaming) inline recognizer_config
// hotwords_buf. Non-transducer or non-hotword models produce an empty result.
[[nodiscard]] TransducerHotwordPreparation
PrepareTransducerHotwords(const ModelInfo& info, std::string_view configured_hotwords,
                          std::string_view inline_hotwords = {});

// Applies the transducer hotword preparation outcome to an offline or online
// sherpa-onnx recognizer config. Backend-specific delivery (temporary file vs.
// inline hotwords_buf) stays in the caller.
template <typename Config>
void ApplyTransducerHotwordConfig(const TransducerHotwordPreparation& prep, Config& config) {
  if (prep.reset_biasing) {
    ResetHotwordBiasingConfig(config);
    return;
  }
  if (prep.enable_modified_beam_search) {
    config.decoding_method = "modified_beam_search";
  }
}

// Emits the shared unsupported-hotwords warning when a user-configured file
// targets a model with supports_hotwords == false. Returns true when handled.
bool WarnIfHotwordsUnsupported(const ModelInfo& info, std::string_view configured_hotwords,
                               std::vector<std::string>& warnings);

} // namespace vinput::daemon::asr
