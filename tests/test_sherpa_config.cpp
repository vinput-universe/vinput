#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <glaze/json/read.hpp>
#include <memory>
#include <sherpa-onnx/c-api/c-api.h>
#include <string>
#include <string_view>

#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"

#include "daemon/asr/asr_config.h"
#include "daemon/asr/backends/sherpa_streaming_backend.h"
#include "daemon/asr/local_asr_model_loader.h"
#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/sherpa_config_helpers.h"

namespace {

using vinput::daemon::asr::ApplyCommonSherpaConfig;
using vinput::daemon::asr::AsrConfig;
using vinput::daemon::asr::ConfigureStreamingRecognizerConfig;
using vinput::daemon::asr::CreateSherpaStreamingBackend;
using vinput::daemon::asr::LocalAsrModelContext;
using vinput::daemon::asr::ResetHotwordBiasingConfig;
using vinput::daemon::asr::SherpaCommonConfigStrings;
using vinput::daemon::asr::StreamingRecognizerConfigContext;

void Expect(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s\n", message);
    std::abort();
  }
}

bool SameString(const char* actual, std::string_view expected) {
  return actual != nullptr && std::string_view(actual) == expected;
}

ModelInfo MakeModelInfo(std::string_view model_json, std::string_view recognizer_json) {
  ModelInfo info;
  const std::string model_text(model_json);
  const std::string recognizer_text(recognizer_json);
  Expect(!bool(glz::read_json(info.model_config, model_text)), "Parse model config");
  Expect(!bool(glz::read_json(info.recognizer_config, recognizer_text)), "Parse recognizer config");
  info.files = {{"bpe_vocab", "/models/shared.vocab"},
                {"rule_fsts", "/models/rules.fst"},
                {"rule_fars", "/models/rules.far"}};
  return info;
}

void TestSharedDefaults() {
  const ModelInfo info = MakeModelInfo("{}", "{}");
  SherpaOnnxOfflineRecognizerConfig offline = {};
  SherpaCommonConfigStrings offline_strings;
  ApplyCommonSherpaConfig(info, offline_strings, offline, "cjkchar");
  Expect(offline.feat_config.sample_rate == 16000, "Default feature sample rate");
  Expect(offline.feat_config.feature_dim == 80, "Default feature dimension");
  Expect(SameString(offline.decoding_method, "greedy_search"), "Default decoding method");
  Expect(offline.max_active_paths == 4, "Default active paths");
  Expect(offline.hotwords_score == 1.5F, "Default hotwords score");
  Expect(offline.blank_penalty == 0.0F, "Default blank penalty");
  Expect(SameString(offline.model_config.provider, "cpu"), "Default provider");
  Expect(offline.model_config.model_type == nullptr, "Unset model type stays unset");
  Expect(SameString(offline.model_config.modeling_unit, "cjkchar"),
         "Offline default modeling unit");
  Expect(SameString(offline.model_config.bpe_vocab, "/models/shared.vocab"), "BPE vocabulary");
  Expect(SameString(offline.rule_fsts, "/models/rules.fst"), "Rule FSTs");
  Expect(SameString(offline.rule_fars, "/models/rules.far"), "Rule FARs");
  Expect(offline.model_config.num_threads == 0, "Threads remain mode-specific");
  Expect(offline.model_config.tokens == nullptr, "Tokens remain mode-specific");
  Expect(offline.lm_config.model == nullptr, "Offline LM remains mode-specific");

  SherpaOnnxOnlineRecognizerConfig online = {};
  SherpaCommonConfigStrings online_strings;
  ApplyCommonSherpaConfig(info, online_strings, online);
  Expect(SameString(online.decoding_method, "greedy_search"), "Shared streaming defaults");
  Expect(SameString(online.model_config.provider, "cpu"), "Streaming provider default");
  Expect(online.model_config.modeling_unit == nullptr, "Streaming has no default modeling unit");
  Expect(online.model_config.num_threads == 0, "Streaming threads remain mode-specific");
  Expect(online.model_config.tokens == nullptr && online.model_config.tokens_buf == nullptr,
         "Streaming tokens remain mode-specific");
  Expect(online.enable_endpoint == 0, "Streaming endpoint remains mode-specific");
}

void TestExplicitCommonSettings() {
  const ModelInfo info =
      MakeModelInfo(R"({"model_type":"zipformer","provider":"cuda","modeling_unit":"bpe"})",
                    R"({"feat_config":{"sample_rate":8000,"feature_dim":64},
          "decoding_method":"modified_beam_search","max_active_paths":8,
          "hotwords_score":2.5,"blank_penalty":-0.2})");
  SherpaOnnxOnlineRecognizerConfig online = {};
  SherpaCommonConfigStrings strings;
  ApplyCommonSherpaConfig(info, strings, online);
  Expect(online.feat_config.sample_rate == 8000 && online.feat_config.feature_dim == 64,
         "Use explicit feature settings");
  Expect(SameString(online.decoding_method, "modified_beam_search"), "Use explicit decoding");
  Expect(SameString(online.model_config.model_type, "zipformer"), "Use explicit model type");
  Expect(SameString(online.model_config.provider, "cuda"), "Use explicit provider");
  Expect(SameString(online.model_config.modeling_unit, "bpe"), "Use explicit modeling unit");
  Expect(online.max_active_paths == 8 && online.hotwords_score == 2.5F,
         "Use explicit decoder knobs");
  Expect(online.blank_penalty == -0.2F, "Use explicit blank penalty");
  Expect(strings.provider == "cuda" && strings.modeling_unit == "bpe",
         "Common strings retain the C pointer contents");
}

void TestAcceptedInputFallbacks() {
  const ModelInfo info = MakeModelInfo(R"({"provider":42,"model_type":"","modeling_unit":""})",
                                       R"({"feat_config":{"sample_rate":"16000","feature_dim":true},
          "decoding_method":12,"max_active_paths":"8","hotwords_score":"2.5",
          "blank_penalty":"0"})");
  SherpaOnnxOfflineRecognizerConfig offline = {};
  SherpaCommonConfigStrings strings;
  ApplyCommonSherpaConfig(info, strings, offline, "cjkchar");
  Expect(offline.feat_config.sample_rate == 16000 && offline.feat_config.feature_dim == 1,
         "Accept numeric strings and booleans");
  Expect(SameString(offline.decoding_method, "greedy_search"), "Wrong-type string falls back");
  Expect(offline.max_active_paths == 8 && offline.hotwords_score == 2.5F,
         "Parse numeric strings for integer and float knobs");
  Expect(offline.blank_penalty == 0.0F, "Parse numeric string for float knob");
  Expect(SameString(offline.model_config.provider, "cpu"), "Wrong-type provider falls back");
  Expect(offline.model_config.model_type == nullptr, "Explicit empty model type stays empty");
  Expect(offline.model_config.modeling_unit == nullptr,
         "Explicit empty modeling unit overrides the default");

  const ModelInfo no_assets;
  SherpaOnnxOnlineRecognizerConfig online = {};
  ApplyCommonSherpaConfig(no_assets, strings, online);
  Expect(online.model_config.bpe_vocab == nullptr && online.rule_fsts == nullptr &&
             online.rule_fars == nullptr,
         "Absent optional paths remain unset");
}

void TestHotwordReset() {
  SherpaOnnxOfflineRecognizerConfig offline = {};
  SherpaOnnxOnlineRecognizerConfig online = {};
  offline.model_config.modeling_unit = "bpe";
  offline.model_config.bpe_vocab = "/models/shared.vocab";
  online.model_config.modeling_unit = "bpe";
  online.model_config.bpe_vocab = "/models/shared.vocab";
  ResetHotwordBiasingConfig(offline);
  ResetHotwordBiasingConfig(online);
  Expect(SameString(offline.model_config.modeling_unit, "cjkchar"), "Reset offline modeling unit");
  Expect(offline.model_config.bpe_vocab == nullptr, "Clear offline BPE vocabulary");
  Expect(SameString(online.model_config.modeling_unit, "cjkchar"), "Reset online modeling unit");
  Expect(online.model_config.bpe_vocab == nullptr, "Clear online BPE vocabulary");
}

void TestStreamingTokenConfig() {
  ModelInfo info;
  info.family = "transducer";
  info.files = {{"tokens", "/models/tokens.txt"},
                {"encoder", "/models/encoder.onnx"},
                {"decoder", "/models/decoder.onnx"},
                {"joiner", "/models/joiner.onnx"}};
  const AsrConfig asr_config;

  const std::string snapshot =
      "<blk> 0\nhello 1\nworld 2\nstreaming_snapshot_long_enough_for_heap_allocation 3\n";
  StreamingRecognizerConfigContext ctx;
  SherpaOnnxOnlineRecognizerConfig online = {};
  std::string error;
  Expect(ConfigureStreamingRecognizerConfig(info, asr_config, snapshot, ctx, online, &error),
         "Streaming recognizer config must accept a valid token snapshot");
  Expect(online.model_config.tokens == nullptr,
         "Streaming recognizer config must keep tokens path null when tokens_buf is set");
  Expect(online.model_config.tokens_buf == snapshot.c_str(),
         "Streaming recognizer config must borrow tokens_buf directly");
  Expect(online.model_config.tokens_buf_size == static_cast<int32_t>(snapshot.size()),
         "Streaming recognizer config must set exact tokens_buf_size");
  Expect(std::string_view(online.model_config.tokens_buf,
                          static_cast<std::size_t>(online.model_config.tokens_buf_size)) ==
             snapshot,
         "Streaming recognizer config must preserve exact snapshot contents");

  const std::string empty_snapshot;
  StreamingRecognizerConfigContext missing_ctx;
  SherpaOnnxOnlineRecognizerConfig missing_online = {};
  Expect(!ConfigureStreamingRecognizerConfig(info, asr_config, empty_snapshot, missing_ctx,
                                             missing_online, &error),
         "Streaming recognizer config must fail when token snapshot is empty");
  Expect(missing_online.model_config.tokens == nullptr &&
             missing_online.model_config.tokens_buf == nullptr &&
             missing_online.model_config.tokens_buf_size == 0,
         "Missing snapshot must not fall back to the tokens file path");
}

void TestStreamingBackendSnapshotOwnershipAndLifetime() {
  LocalAsrProvider provider;
  provider.id = "local.streaming";

  std::unique_ptr<vinput::daemon::asr::AsrBackend> backend;
  {
    LocalAsrModelContext context;
    context.info.backend = "sherpa-streaming";
    context.info.family = "unsupported_family";
    context.info.supports_hotwords = true;
    context.info.supports_token_timestamps = true;
    context.info.files = {{"tokens", "/models/tokens.txt"}};
    context.tokens_buf =
        "<blk> 0\nstreaming_heap_token_snapshot_owned_by_backend_beyond_sso_threshold 1\n";

    std::string error;
    backend = CreateSherpaStreamingBackend(provider, std::move(context), &error);
    Expect(backend != nullptr && error.empty(),
           "CreateSherpaStreamingBackend must succeed with moved context");
    Expect(context.tokens_buf.empty(),
           "CreateSherpaStreamingBackend must move tokens_buf instead of copying");
  }

  const auto descriptor = backend->Describe();
  Expect(descriptor.provider_id == provider.id, "Backend retains provider id");
  Expect(descriptor.backend_id == "sherpa-streaming", "Backend reports sherpa-streaming id");
  Expect(descriptor.capabilities.supports_streaming, "Backend reports streaming capability");
  Expect(descriptor.capabilities.supports_hotwords, "Backend preserves hotwords capability");
  Expect(descriptor.capabilities.supports_token_timestamps,
         "Backend preserves token timestamp capability");

  // Even after the original context scope ends, Warmup reaches family validation
  // (meaning the non-empty moved tokens_buf check passed without falling back to tokens path).
  std::string warmup_error;
  Expect(!backend->Warmup(&warmup_error), "Unsupported family fails cleanly during Warmup");
  Expect(warmup_error.find("unsupported_family") != std::string::npos,
         "Warmup uses the moved tokens snapshot and reaches family dispatch");

  // Missing snapshot on a transducer model must still fail without falling back to tokens path.
  LocalAsrModelContext missing_snapshot_context;
  missing_snapshot_context.info.backend = "sherpa-streaming";
  missing_snapshot_context.info.family = "transducer";
  missing_snapshot_context.info.files = {{"tokens", "/models/tokens.txt"},
                                         {"encoder", "/models/encoder.onnx"},
                                         {"decoder", "/models/decoder.onnx"},
                                         {"joiner", "/models/joiner.onnx"}};
  std::string create_error;
  auto missing_backend =
      CreateSherpaStreamingBackend(provider, std::move(missing_snapshot_context), &create_error);
  Expect(missing_backend != nullptr, "Backend construction stays lazy");
  Expect(!missing_backend->Warmup(&warmup_error),
         "Warmup must fail when tokens_buf is empty despite tokens path");
  Expect(warmup_error.find("streaming tokens snapshot") != std::string::npos,
         "Warmup refuses to fall back to tokens file path");
}

} // namespace

int main() {
  TestSharedDefaults();
  TestExplicitCommonSettings();
  TestAcceptedInputFallbacks();
  TestHotwordReset();
  TestStreamingTokenConfig();
  TestStreamingBackendSnapshotOwnershipAndLifetime();
  std::printf("All test_sherpa_config tests passed!\n");
  return 0;
}
