#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <glaze/json/read.hpp>
#include <memory>
#include <sherpa-onnx/c-api/c-api.h>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/config/core_config_types.h"
#include "common/utils/file_utils.h"

#include "daemon/asr/backends/sherpa_streaming_backend.h"
#include "daemon/asr/local_asr_model_loader.h"
#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/sherpa_config_helpers.h"

namespace {

using vinput::daemon::asr::ApplyCommonSherpaConfig;
using vinput::daemon::asr::ApplyHotwordWarningReset;
using vinput::daemon::asr::ApplyStreamingTokensConfig;
using vinput::daemon::asr::ApplyTransducerHotwordConfig;
using vinput::daemon::asr::CreateSherpaStreamingBackend;
using vinput::daemon::asr::LocalAsrModelContext;
using vinput::daemon::asr::PrepareTransducerHotwords;
using vinput::daemon::asr::ResetHotwordBiasingConfig;
using vinput::daemon::asr::SherpaCommonConfigStrings;
using vinput::daemon::asr::WarnIfHotwordsUnsupported;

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
  const std::string snapshot =
      "<blk> 0\nhello 1\nworld 2\nstreaming_snapshot_long_enough_for_heap_allocation 3\n";
  SherpaOnnxOnlineRecognizerConfig online = {};
  online.model_config.tokens = "/models/tokens.txt";
  Expect(ApplyStreamingTokensConfig(snapshot, online),
         "Streaming token config must accept a valid token snapshot");
  Expect(online.model_config.tokens == nullptr,
         "Streaming token config must clear tokens path when tokens_buf is set");
  Expect(online.model_config.tokens_buf == snapshot.c_str(),
         "Streaming token config must borrow tokens_buf directly");
  Expect(std::cmp_equal(online.model_config.tokens_buf_size, snapshot.size()),
         "Streaming token config must set exact tokens_buf_size");
  Expect(std::string_view(online.model_config.tokens_buf,
                          static_cast<std::size_t>(online.model_config.tokens_buf_size)) ==
             snapshot,
         "Streaming token config must preserve exact snapshot contents");

  SherpaOnnxOnlineRecognizerConfig missing_online = {};
  missing_online.model_config.tokens = "/models/tokens.txt";
  const std::string empty_snapshot;
  Expect(!ApplyStreamingTokensConfig(empty_snapshot, missing_online),
         "Streaming token config must fail when token snapshot is empty");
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
    context.info.family = "transducer";
    context.info.supports_hotwords = true;
    context.info.supports_token_timestamps = true;
    context.info.files = {{"tokens", "/models/tokens.txt"},
                          {"encoder", "/models/encoder.onnx"},
                          {"decoder", "/models/decoder.onnx"},
                          {"joiner", "/models/joiner.onnx"}};
    context.tokens_buf =
        "<blk> 0\nstreaming_heap_token_snapshot_owned_by_backend_beyond_sso_threshold 1\n";

    std::string error;
    backend = CreateSherpaStreamingBackend(provider, std::move(context), &error);
    Expect(backend != nullptr && error.empty(),
           "CreateSherpaStreamingBackend must succeed with moved context");
  }

  const auto descriptor = backend->Describe();
  Expect(descriptor.provider_id == provider.id, "Backend retains provider id");
  Expect(descriptor.backend_id == "sherpa-streaming", "Backend reports sherpa-streaming id");
  Expect(descriptor.capabilities.supports_streaming, "Backend reports streaming capability");
  Expect(descriptor.capabilities.supports_hotwords, "Backend preserves hotwords capability");
  Expect(descriptor.capabilities.supports_token_timestamps,
         "Backend preserves token timestamp capability");

  // After the original context scope ends, Warmup consumes the moved snapshot
  // and only fails at recognizer creation because the model assets are absent.
  std::string warmup_error;
  Expect(!backend->Warmup(&warmup_error), "Warmup fails with nonexistent model assets");
  Expect(
      warmup_error.find("failed to create sherpa-streaming recognizer for family 'transducer'") !=
          std::string::npos,
      "Warmup consumes the moved token snapshot and reaches recognizer creation");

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

ModelInfo MakeTransducerInfo(std::string_view family, std::string_view unit,
                             const std::string& bpe_vocab = {},
                             const std::string& bundled_hotwords = {}) {
  ModelInfo info;
  info.family = std::string(family);
  info.supports_hotwords = true;
  info.model_config["modeling_unit"] = std::string(unit);
  if (!bpe_vocab.empty()) {
    info.files["bpe_vocab"] = bpe_vocab;
  }
  if (!bundled_hotwords.empty()) {
    info.files["hotwords_file"] = bundled_hotwords;
  }
  return info;
}

template <typename Config> void ExpectBiasingPreserved(const Config& config, const char* message) {
  Expect(SameString(config.model_config.modeling_unit, "bpe"), message);
  Expect(SameString(config.model_config.bpe_vocab, "/models/shared.vocab"), message);
}

template <typename Config> void ExpectBiasingReset(const Config& config, const char* message) {
  Expect(SameString(config.model_config.modeling_unit, "cjkchar"), message);
  Expect(config.model_config.bpe_vocab == nullptr, message);
}

void CheckOfflineWarningReset(const ModelInfo& info, std::span<const std::string> warnings,
                              bool should_reset, const char* message) {
  SherpaOnnxOfflineRecognizerConfig config = {};
  SherpaCommonConfigStrings strings;
  ApplyCommonSherpaConfig(info, strings, config, "cjkchar");
  ApplyHotwordWarningReset(info, warnings, false, config);
  if (should_reset) {
    ExpectBiasingReset(config, message);
    return;
  }
  ExpectBiasingPreserved(config, message);
}

void CheckStreamingWarningReset(const ModelInfo& info, std::span<const std::string> warnings,
                                bool should_reset, const char* message) {
  SherpaOnnxOnlineRecognizerConfig config = {};
  SherpaCommonConfigStrings strings;
  ApplyCommonSherpaConfig(info, strings, config);
  ApplyHotwordWarningReset(info, warnings, true, config);
  if (should_reset) {
    ExpectBiasingReset(config, message);
    return;
  }
  ExpectBiasingPreserved(config, message);
}

void TestSharedHotwordPrecedence() {
  const auto temp_dir = vinput::file::ScopedTempDir::Create();
  Expect(temp_dir != nullptr, "Create temp dir for shared transducer precedence test");

  const auto vocab = temp_dir->Path() / "bpe.vocab";
  const auto shared = temp_dir->Path() / "shared.txt";
  const auto bundled = temp_dir->Path() / "bundled.txt";
  const auto empty = temp_dir->Path() / "empty.txt";
  Expect(vinput::file::AtomicWriteTextFile(vocab, "<unk>\t0\n\xe2\x96\x81hello\t-1\n").has_value(),
         "Write BPE vocab");
  Expect(vinput::file::AtomicWriteTextFile(shared, "hello:3.0\n").has_value(),
         "Write shared hotwords");
  Expect(vinput::file::AtomicWriteTextFile(bundled, "hello:2.0\n").has_value(),
         "Write bundled hotwords");
  Expect(vinput::file::AtomicWriteTextFile(empty, "\n").has_value(), "Write empty hotwords");

  const ModelInfo info = MakeTransducerInfo("transducer", "bpe", vocab.string(), bundled.string());

  const auto offline_shared = PrepareTransducerHotwords(info, shared.string());
  const auto online_shared = PrepareTransducerHotwords(info, shared.string(), "inline\n");
  Expect(offline_shared.hotwords == "hello :3.0\n", "Offline uses shared hotwords file");
  Expect(online_shared.hotwords == "hello :3.0\n", "Online uses shared hotwords file");
  Expect(offline_shared.warnings.empty(), "Valid shared hotwords produce no offline warnings");
  Expect(online_shared.warnings.empty(), "Valid shared hotwords produce no online warnings");
  Expect(offline_shared.enable_modified_beam_search, "Offline enables modified beam search");
  Expect(online_shared.enable_modified_beam_search, "Online enables modified beam search");
  Expect(!offline_shared.reset_biasing, "Valid offline hotwords do not reset biasing");
  Expect(!online_shared.reset_biasing, "Valid online hotwords do not reset biasing");

  SherpaOnnxOfflineRecognizerConfig offline_cfg = {};
  SherpaOnnxOnlineRecognizerConfig online_cfg = {};
  SherpaCommonConfigStrings offline_strings;
  SherpaCommonConfigStrings online_strings;
  ApplyCommonSherpaConfig(info, offline_strings, offline_cfg, "cjkchar");
  ApplyCommonSherpaConfig(info, online_strings, online_cfg);
  ApplyTransducerHotwordConfig(offline_shared, offline_cfg);
  ApplyTransducerHotwordConfig(online_shared, online_cfg);
  Expect(SameString(offline_cfg.decoding_method, "modified_beam_search"),
         "Offline switches to modified_beam_search for valid hotwords");
  Expect(SameString(online_cfg.decoding_method, "modified_beam_search"),
         "Online switches to modified_beam_search for valid hotwords");
  Expect(SameString(offline_cfg.model_config.modeling_unit, "bpe"),
         "Offline preserves BPE modeling unit for valid hotwords");
  Expect(SameString(online_cfg.model_config.modeling_unit, "bpe"),
         "Online preserves BPE modeling unit for valid hotwords");

  const auto offline_empty = PrepareTransducerHotwords(info, empty.string());
  const auto online_empty = PrepareTransducerHotwords(info, empty.string(), "inline\n");
  Expect(offline_empty.hotwords.empty(), "Empty shared file suppresses offline bundled file");
  Expect(online_empty.hotwords.empty(), "Empty shared file suppresses online bundled file");
  Expect(!online_empty.use_inline_hotwords, "Empty shared file suppresses online inline buffer");
  Expect(!offline_empty.enable_modified_beam_search, "Empty shared file keeps offline decoding");
  Expect(!online_empty.enable_modified_beam_search, "Empty shared file keeps online decoding");
  Expect(!offline_empty.reset_biasing, "Empty shared file does not reset offline biasing");
  Expect(!online_empty.reset_biasing, "Empty shared file does not reset online biasing");
}

void TestBundledFallbackAndTransducerUnits() {
  const auto temp_dir = vinput::file::ScopedTempDir::Create();
  Expect(temp_dir != nullptr, "Create temp dir for bundled fallback test");

  const auto vocab = temp_dir->Path() / "bpe.vocab";
  const auto shared = temp_dir->Path() / "shared.txt";
  const auto bundled = temp_dir->Path() / "bundled.txt";
  Expect(vinput::file::AtomicWriteTextFile(vocab, "<unk>\t0\n\xe2\x96\x81hello\t-1\n").has_value(),
         "Write BPE vocab");
  Expect(vinput::file::AtomicWriteTextFile(shared, "hello:3.0\n").has_value(),
         "Write shared hotwords");
  Expect(vinput::file::AtomicWriteTextFile(bundled, "hello:2.0\n").has_value(),
         "Write bundled hotwords");

  const ModelInfo info = MakeTransducerInfo("transducer", "bpe", vocab.string(), bundled.string());
  const auto offline_bundled = PrepareTransducerHotwords(info, {});
  const auto online_bundled = PrepareTransducerHotwords(info, {}, "inline\n");
  Expect(offline_bundled.hotwords == "hello :2.0\n", "Offline falls back to bundled hotwords");
  Expect(online_bundled.hotwords == "hello :2.0\n", "Online falls back to bundled hotwords");
  Expect(!online_bundled.use_inline_hotwords,
         "Bundled hotwords_file takes precedence over inline buffer");

  for (const auto* unit : {"cjkchar", "bpe", "bbpe", "cjkchar+bpe"}) {
    const std::string unit_vocab = std::string(unit) == "cjkchar" ? "" : vocab.string();
    const ModelInfo unit_info = MakeTransducerInfo("nemo_transducer", unit, unit_vocab);
    const auto prep = PrepareTransducerHotwords(unit_info, shared.string());
    Expect(prep.hotwords == "hello :3.0\n", "Supported unit prepares normalized hotwords");
    Expect(prep.warnings.empty(), "Supported unit produces no warnings");
    Expect(prep.enable_modified_beam_search, "Supported unit enables modified beam search");
    Expect(!prep.reset_biasing, "Supported unit does not reset biasing");
  }
}

void TestTransducerDegradation() {
  const auto temp_dir = vinput::file::ScopedTempDir::Create();
  Expect(temp_dir != nullptr, "Create temp dir for degradation test");

  const auto vocab = temp_dir->Path() / "bpe.vocab";
  const auto oov = temp_dir->Path() / "oov.txt";
  Expect(vinput::file::AtomicWriteTextFile(vocab, "<unk>\t0\n\xe2\x96\x81hello\t-1\n").has_value(),
         "Write BPE vocab");
  Expect(vinput::file::AtomicWriteTextFile(oov, "\xe9\xbe\x98:3\n").has_value(),
         "Write OOV hotword");

  const ModelInfo bpe_info = MakeTransducerInfo("transducer", "bpe", vocab.string());
  const auto offline_oov = PrepareTransducerHotwords(bpe_info, oov.string());
  const auto online_oov = PrepareTransducerHotwords(bpe_info, oov.string(), "inline\n");
  Expect(offline_oov.hotwords.empty(), "Degraded offline batch omits hotwords");
  Expect(online_oov.hotwords.empty(), "Degraded online batch omits hotwords");
  Expect(offline_oov.warnings.size() == 1, "Degraded offline batch emits one warning");
  Expect(online_oov.warnings == offline_oov.warnings,
         "Both backends produce identical degradation warnings");
  Expect(offline_oov.reset_biasing, "Degraded offline batch requests biasing reset");
  Expect(online_oov.reset_biasing, "Degraded online batch requests biasing reset");
  Expect(!offline_oov.enable_modified_beam_search, "Degraded offline keeps base decoding");
  Expect(!online_oov.enable_modified_beam_search, "Degraded online keeps base decoding");

  SherpaOnnxOfflineRecognizerConfig offline_cfg = {};
  SherpaOnnxOnlineRecognizerConfig online_cfg = {};
  SherpaCommonConfigStrings offline_strings;
  SherpaCommonConfigStrings online_strings;
  ApplyCommonSherpaConfig(bpe_info, offline_strings, offline_cfg, "cjkchar");
  ApplyCommonSherpaConfig(bpe_info, online_strings, online_cfg);
  ApplyTransducerHotwordConfig(offline_oov, offline_cfg);
  ApplyTransducerHotwordConfig(online_oov, online_cfg);
  Expect(SameString(offline_cfg.decoding_method, "greedy_search"),
         "Degraded offline preserves greedy_search");
  Expect(SameString(online_cfg.decoding_method, "greedy_search"),
         "Degraded online preserves greedy_search");
  Expect(SameString(offline_cfg.model_config.modeling_unit, "cjkchar"),
         "Degraded offline resets modeling_unit");
  Expect(offline_cfg.model_config.bpe_vocab == nullptr, "Degraded offline clears bpe_vocab");
  Expect(SameString(online_cfg.model_config.modeling_unit, "cjkchar"),
         "Degraded online resets modeling_unit");
  Expect(online_cfg.model_config.bpe_vocab == nullptr, "Degraded online clears bpe_vocab");
}

void TestStreamingInlineFallback() {
  const auto temp_dir = vinput::file::ScopedTempDir::Create();
  Expect(temp_dir != nullptr, "Create temp dir for inline fallback test");

  const auto vocab = temp_dir->Path() / "bpe.vocab";
  Expect(vinput::file::AtomicWriteTextFile(vocab, "<unk>\t0\n\xe2\x96\x81hello\t-1\n").has_value(),
         "Write BPE vocab");

  const ModelInfo bpe_info = MakeTransducerInfo("transducer", "bpe", vocab.string());
  const auto online_inline_ok = PrepareTransducerHotwords(bpe_info, {}, "hello\n");
  const auto offline_no_inline = PrepareTransducerHotwords(bpe_info, {});
  Expect(online_inline_ok.use_inline_hotwords,
         "Streaming uses inline hotwords_buf fallback when assets validate");
  Expect(online_inline_ok.enable_modified_beam_search,
         "Valid inline hotwords enable modified_beam_search");
  Expect(!online_inline_ok.reset_biasing, "Valid inline hotwords do not reset biasing");
  Expect(online_inline_ok.warnings.empty(), "Valid inline hotwords emit no warnings");
  Expect(!offline_no_inline.use_inline_hotwords, "Offline has no inline hotwords fallback");
  Expect(!offline_no_inline.enable_modified_beam_search,
         "Offline leaves decoding unchanged without hotword files");
  Expect(!offline_no_inline.reset_biasing, "Offline without hotwords does not reset biasing");
  Expect(offline_no_inline.warnings.empty(), "Offline without hotwords emits no warnings");

  const ModelInfo broken_bpe = MakeTransducerInfo("transducer", "bpe");
  const auto online_inline_bad = PrepareTransducerHotwords(broken_bpe, {}, "hello\n");
  Expect(!online_inline_bad.use_inline_hotwords, "Broken inline assets disable inline hotwords");
  Expect(!online_inline_bad.enable_modified_beam_search, "Broken inline assets keep base decoding");
  Expect(online_inline_bad.reset_biasing, "Broken inline assets reset biasing");
  Expect(online_inline_bad.warnings.size() == 1, "Broken inline assets emit one warning");
}

void TestNonTransducerAndUnsupportedPreserveConfig() {
  for (const auto* family : {"funasr_nano", "qwen3_asr", "paraformer"}) {
    const ModelInfo non_transducer = MakeTransducerInfo(family, "bpe", "/models/shared.vocab");
    const auto prep = PrepareTransducerHotwords(non_transducer, "/tmp/ignored.txt", "inline\n");
    Expect(prep.hotwords.empty(), "Non-transducer produces no transducer hotwords");
    Expect(prep.warnings.empty(), "Non-transducer produces no transducer warnings");
    Expect(!prep.use_inline_hotwords, "Non-transducer does not use inline hotwords");
    Expect(!prep.enable_modified_beam_search,
           "Non-transducer does not enable modified_beam_search");
    Expect(!prep.reset_biasing, "Non-transducer does not reset biasing");

    SherpaOnnxOnlineRecognizerConfig online_cfg = {};
    SherpaCommonConfigStrings strings;
    ApplyCommonSherpaConfig(non_transducer, strings, online_cfg);
    ApplyTransducerHotwordConfig(prep, online_cfg);
    Expect(SameString(online_cfg.model_config.modeling_unit, "bpe"),
           "Non-transducer keeps BPE modeling_unit intact");
    Expect(SameString(online_cfg.model_config.bpe_vocab, "/models/shared.vocab"),
           "Non-transducer keeps BPE vocab path intact");
  }

  ModelInfo unsupported = MakeTransducerInfo("transducer", "bpe", "/models/shared.vocab");
  unsupported.supports_hotwords = false;
  std::vector<std::string> warnings;
  Expect(!WarnIfHotwordsUnsupported(unsupported, {}, warnings),
         "No unsupported warning when no hotwords file is configured");
  Expect(warnings.empty(), "Warnings stay empty when no hotwords file is configured");
  CheckOfflineWarningReset(unsupported, warnings, false,
                           "Offline unconfigured unsupported model keeps biasing");
  CheckStreamingWarningReset(unsupported, warnings, false,
                             "Streaming unconfigured unsupported model keeps biasing");
  Expect(WarnIfHotwordsUnsupported(unsupported, "/tmp/user.txt", warnings),
         "Unsupported warning emitted when user configures hotwords for non-hotword model");
  Expect(warnings.size() == 1, "Unsupported warning adds one message");
  CheckOfflineWarningReset(unsupported, warnings, true,
                           "Offline unsupported transducer warning resets biasing");
  CheckStreamingWarningReset(unsupported, warnings, true,
                             "Streaming unsupported warning resets biasing");

  const auto prep = PrepareTransducerHotwords(unsupported, "/tmp/user.txt", "inline\n");
  Expect(!prep.reset_biasing, "Unsupported hotword model does not reset biasing");
  Expect(!prep.enable_modified_beam_search, "Unsupported hotword model keeps base decoding");
  Expect(prep.warnings.empty(), "Unsupported hotword model skips transducer preparation");
}

void TestHotwordWarningResetPolicy() {
  const ModelInfo transducer = MakeTransducerInfo("transducer", "bpe", "/models/shared.vocab");
  const ModelInfo nemo = MakeTransducerInfo("nemo_transducer", "bpe", "/models/shared.vocab");
  const ModelInfo prompt = MakeTransducerInfo("funasr_nano", "bpe", "/models/shared.vocab");
  const ModelInfo other = MakeTransducerInfo("paraformer", "bpe", "/models/shared.vocab");
  const std::vector<std::string> no_warnings;
  const std::vector<std::string> warnings = {"hotword warning"};

  CheckOfflineWarningReset(transducer, no_warnings, false,
                           "Offline without warnings keeps biasing");
  CheckOfflineWarningReset(transducer, warnings, true, "Offline transducer warning resets biasing");
  CheckOfflineWarningReset(nemo, warnings, true, "Offline nemo_transducer warning resets biasing");
  CheckOfflineWarningReset(prompt, no_warnings, false,
                           "Offline prompt without warnings keeps biasing");
  CheckOfflineWarningReset(prompt, warnings, false, "Offline prompt warning preserves biasing");
  CheckOfflineWarningReset(other, warnings, false,
                           "Offline non-transducer warning preserves biasing");

  CheckStreamingWarningReset(transducer, no_warnings, false,
                             "Streaming without warnings keeps biasing");
  CheckStreamingWarningReset(transducer, warnings, true,
                             "Streaming transducer warning resets biasing");
  CheckStreamingWarningReset(prompt, warnings, true,
                             "Streaming resets biasing for every hotword warning");
  CheckStreamingWarningReset(other, warnings, true,
                             "Streaming non-transducer warning resets biasing");
}

void TestPreparedHotwordWarningTotal() {
  const auto temp_dir = vinput::file::ScopedTempDir::Create();
  Expect(temp_dir != nullptr, "Create temp dir for warning total test");

  const auto vocab = temp_dir->Path() / "bpe.vocab";
  Expect(vinput::file::AtomicWriteTextFile(vocab, "<unk>\t0\n\xe2\x96\x81hello\t-1\n").has_value(),
         "Write BPE vocab");
  std::string content;
  for (int i = 0; i < 7; ++i) {
    content += "SecretEntry\xe9\xbe\x98\n"; // 龘
  }
  const auto hotwords = temp_dir->Path() / "invalid.txt";
  Expect(vinput::file::AtomicWriteTextFile(hotwords, content).has_value(),
         "Write invalid hotwords");

  const ModelInfo info = MakeTransducerInfo("transducer", "bpe", vocab.string());
  const auto prep = PrepareTransducerHotwords(info, hotwords.string());
  Expect(prep.warnings.size() == vinput::asr::kMaxHotwordDetailedWarnings,
         "Prepared hotwords cap detailed warnings");
  Expect(prep.total_warnings == 7, "Prepared hotwords preserve true total warning count");
  Expect(prep.hotwords.empty(), "Invalid hotwords disable prepared batch");
  for (const auto& warning : prep.warnings) {
    Expect(warning.find("SecretEntry") == std::string::npos,
           "Prepared warning omits private hotword");
  }
}

} // namespace

int main() {
  TestSharedDefaults();
  TestExplicitCommonSettings();
  TestAcceptedInputFallbacks();
  TestHotwordReset();
  TestStreamingTokenConfig();
  TestStreamingBackendSnapshotOwnershipAndLifetime();
  TestSharedHotwordPrecedence();
  TestBundledFallbackAndTransducerUnits();
  TestTransducerDegradation();
  TestStreamingInlineFallback();
  TestNonTransducerAndUnsupportedPreserveConfig();
  TestHotwordWarningResetPolicy();
  TestPreparedHotwordWarningTotal();
  std::printf("All test_sherpa_config tests passed!\n");
  return 0;
}
