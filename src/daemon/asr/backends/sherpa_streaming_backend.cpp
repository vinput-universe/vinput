#include "daemon/asr/backends/sherpa_streaming_backend.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fmt/printf.h>
#include <glaze/json/json_t.hpp>
#include <memory>
#include <mutex>
#include <optional>
#include <sherpa-onnx/c-api/c-api.h>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/asr/recognition_result.h"
#include "common/config/core_config_types.h"
#include "common/i18n.h"
#include "common/json/json_access.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/debug_log.h"
#include "common/utils/string_utils.h"

#include "daemon/asr/asr_config.h"
#include "daemon/asr/local_asr_model_loader.h"
#include "daemon/asr/runtime/recognition_contract.h"
#include "daemon/asr/sherpa_capi.h"
#include "daemon/asr/sherpa_json_helpers.h"
#include "daemon/asr/sherpa_tokens.h"

namespace vinput::daemon::asr {

using vinput::asr::IsTransducerHotwordFamily;
using vinput::asr::LoadTransducerHotwordsForModel;
using vinput::asr::ValidateTransducerHotwordAssets;

namespace {

constexpr int32_t kStreamingSampleRate = 16000;
// Streaming encoders require trailing silence exceeding their chunk + right-context
// window before InputFinished() so IsReady() flushes the final speech frames
// (e.g. 960ms Zipformer models have T=109 frames = 1.09s; 1.20s covers 320/640/960ms).
constexpr std::size_t kTailPaddingSamples = (std::size_t{16000} * 120) / 100;

int ChooseNumThreads(const glz::json_t& model_cfg, int runtime_default) {
  if (runtime_default > 0) {
    return runtime_default;
  }
  return JsonInt(model_cfg, "num_threads", 1);
}

// Callers pass a nullable error sink throughout this backend; these two helpers
// keep the null check in one place instead of repeating it at every exit path.
void SetError(std::string* error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

void ClearError(std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
}

class SherpaStreamingSession : public RecognitionSession {
public:
  enum class Phase : std::uint8_t {
    Active,
    Finished,
    Cancelled,
  };

  SherpaStreamingSession(const sherpa::OnlineRecognizer* recognizer, sherpa::OnlineStream stream,
                         bool set_is_final_on_finish)
      : recognizer_(recognizer), stream_(std::move(stream)),
        set_is_final_on_finish_(set_is_final_on_finish) {}

  SherpaStreamingSession(const SherpaStreamingSession&) = delete;
  SherpaStreamingSession& operator=(const SherpaStreamingSession&) = delete;
  SherpaStreamingSession(SherpaStreamingSession&&) = delete;
  SherpaStreamingSession& operator=(SherpaStreamingSession&&) = delete;

  ~SherpaStreamingSession() override { Reset(); }

  using RecognitionSession::PushAudio;

  bool PushAudio(std::span<const float> samples, std::string* error) override {
    if (phase_ != Phase::Active) {
      if (error != nullptr) {
        *error = phase_ == Phase::Cancelled ? _("Recognition session was cancelled.")
                                            : _("Recognition session already finished.");
      }
      return false;
    }

    if (!stream_.Valid() || recognizer_ == nullptr || !recognizer_->Valid()) {
      if (error != nullptr) {
        *error = _("Streaming recognizer is not initialized.");
      }
      return false;
    }

    if (samples.empty()) {
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }

    UpdateAudioStats(samples);

    stream_.AcceptWaveform(16000, samples.data(), static_cast<int32_t>(samples.size()));
    DecodeAvailable();

    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  bool PushAudio(std::span<const int16_t> pcm, std::string* error) override {
    std::vector<float> samples(pcm.size());
    for (std::size_t i = 0; i < pcm.size(); ++i) {
      samples[i] = static_cast<float>(pcm[i]) / 32768.0F;
    }
    return PushAudio(std::span<const float>(samples), error);
  }

  bool Finish(std::string* error) override {
    if (phase_ == Phase::Cancelled) {
      if (error != nullptr) {
        *error = _("Recognition session was cancelled.");
      }
      return false;
    }
    if (phase_ == Phase::Finished) {
      if (error != nullptr) {
        error->clear();
      }
      return true;
    }

    if (!stream_.Valid() || recognizer_ == nullptr || !recognizer_->Valid()) {
      if (error != nullptr) {
        *error = _("Streaming recognizer is not initialized.");
      }
      return false;
    }

    phase_ = Phase::Finished;
    if (total_samples_ > 0) {
      const std::vector<float> tail_padding(kTailPaddingSamples, 0.0F);
      stream_.AcceptWaveform(kStreamingSampleRate, tail_padding.data(),
                             static_cast<int32_t>(tail_padding.size()));
      if (set_is_final_on_finish_) {
        stream_.SetOption("is_final", "1");
      }
    }
    stream_.InputFinished();
    DecodeAvailable();

    AppendFinalResult();
    events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});

    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  void Cancel() override {
    phase_ = Phase::Cancelled;
    events_.clear();
    events_.push_back({RecognitionEventKind::Completed, {}, {}, {}});
    Reset();
  }

  std::vector<RecognitionEvent> PollEvents() override {
    auto events = std::move(events_);
    events_.clear();
    return events;
  }

private:
  // Queues the FinalText event (deduplicating the trailing partial) or, for an
  // empty result, logs the finish-time audio stats. Split out of Finish() to
  // keep the endpoint readable and under the complexity gate.
  void AppendFinalResult() {
    auto result = GetCurrentResult(true);
    auto& text = result.text;
    VLOG_DEBUG("streaming finish current result bytes={}", text.size());
    if (!text.empty()) {
      if (text != last_partial_text_) {
        events_.push_back({RecognitionEventKind::PartialText, text, {}, {}});
        last_partial_text_ = text;
      }
      events_.push_back(
          {RecognitionEventKind::FinalText, std::move(text), {}, std::move(result.tokens)});
      VLOG_DEBUG("streaming queued final result");
      return;
    }
    const double rms =
        total_samples_ > 0 ? std::sqrt(sum_squares_ / static_cast<double>(total_samples_)) : 0.0;
    VLOG_DEBUG("streaming finish produced empty text samples={} peak={:.4f} rms={:.4f}",
               total_samples_, peak_abs_, rms);
  }

  void UpdateAudioStats(std::span<const float> samples) {
    total_samples_ += samples.size();
    for (const float sample : samples) {
      const double amplitude = std::fabs(static_cast<double>(sample));
      peak_abs_ = std::max(peak_abs_, amplitude);
      sum_squares_ += amplitude * amplitude;
    }
  }

  void DecodeAvailable() {
    if (!stream_.Valid() || recognizer_ == nullptr || !recognizer_->Valid()) {
      return;
    }

    int decode_iterations = 0;
    while (recognizer_->IsReady(stream_)) {
      ++decode_iterations;
      recognizer_->Decode(stream_);
      const std::string text = GetCurrentResult(false).text;
      if (!text.empty() && text != last_partial_text_) {
        last_partial_text_ = text;
        VLOG_DEBUG("streaming partial result bytes={} decode_iterations={}", text.size(),
                   decode_iterations);
        events_.push_back({RecognitionEventKind::PartialText, text, {}, {}});
      }
    }
    if (decode_iterations > 0) {
      VLOG_DEBUG("streaming decode loop completed iterations={}", decode_iterations);
    }
  }

  [[nodiscard]] sherpa::Transcript GetCurrentResult(bool final) const {
    if (!stream_.Valid() || recognizer_ == nullptr || !recognizer_->Valid()) {
      return {};
    }

    auto result = recognizer_->GetResult(stream_, final);
    result.text = vinput::str::Trim(result.text);
    vinput::result::TrimTokenEdges(result.tokens);
    VLOG_DEBUG("streaming current result bytes={}", result.text.size());
    return result;
  }

  void Reset() {
    stream_ = sherpa::OnlineStream{};
    recognizer_ = nullptr;
  }

  const sherpa::OnlineRecognizer* recognizer_ = nullptr;
  sherpa::OnlineStream stream_;
  bool set_is_final_on_finish_ = false;
  Phase phase_ = Phase::Active;
  std::size_t total_samples_ = 0;
  double peak_abs_ = 0.0;
  double sum_squares_ = 0.0;
  std::string last_partial_text_;
  std::vector<RecognitionEvent> events_;
};

// Own metadata strings and hotword buffers; resource paths and the token
// snapshot are borrowed from ModelInfo.
struct StreamingRecognizerConfigContext {
  std::string explicit_model_type;
  std::string modeling_unit;
  std::string hotwords_buf;
  std::string normalized_transducer_hotwords;
  std::vector<std::string> hotword_warnings;
  std::string p_provider;
  std::string p_decoding_method;
  bool use_hotwords_buf = false;
};

void ConfigureCommonSettings(const ModelInfo& info, const AsrConfig& asr_config,
                             StreamingRecognizerConfigContext& ctx,
                             SherpaOnnxOnlineRecognizerConfig& config) {
  const auto& recognizer_cfg = info.recognizer_config;
  const auto& model_cfg = info.model_config;
  const auto& feat_cfg = vinput::json::Object(recognizer_cfg, "feat_config");

  ctx.explicit_model_type = JsonString(model_cfg, "model_type");
  ctx.modeling_unit = JsonString(model_cfg, "modeling_unit");
  ctx.hotwords_buf = JsonString(recognizer_cfg, "hotwords_buf");

  config.feat_config.sample_rate = JsonInt(feat_cfg, "sample_rate", 16000);
  config.feat_config.feature_dim = JsonInt(feat_cfg, "feature_dim", 80);

  const auto& tokens_path = info.File("tokens");
  if (!info.tokens_buf.empty()) {
    config.model_config.tokens_buf = info.tokens_buf.c_str();
    config.model_config.tokens_buf_size = static_cast<int32_t>(info.tokens_buf.size());
  } else if (!tokens_path.empty()) {
    // Upstream rejects a token file alongside tokens_buf, so keep them exclusive.
    config.model_config.tokens = tokens_path.c_str();
  }
  config.model_config.num_threads = ChooseNumThreads(model_cfg, asr_config.thread_num);
  ctx.p_provider = JsonString(model_cfg, "provider", "cpu");
  config.model_config.provider = ctx.p_provider.c_str();
  ctx.p_decoding_method = JsonString(recognizer_cfg, "decoding_method", "greedy_search");
  config.decoding_method = ctx.p_decoding_method.c_str();
  config.max_active_paths = JsonInt(recognizer_cfg, "max_active_paths", 4);
  config.blank_penalty = JsonFloat(recognizer_cfg, "blank_penalty", 0.0F);
  config.enable_endpoint = JsonBool(recognizer_cfg, "enable_endpoint", true) ? 1 : 0;
  config.rule1_min_trailing_silence = JsonFloat(recognizer_cfg, "rule1_min_trailing_silence", 2.4F);
  config.rule2_min_trailing_silence = JsonFloat(recognizer_cfg, "rule2_min_trailing_silence", 1.2F);
  config.rule3_min_utterance_length =
      JsonFloat(recognizer_cfg, "rule3_min_utterance_length", 20.0F);
  config.hotwords_score = JsonFloat(recognizer_cfg, "hotwords_score", 1.5F);

  if (!ctx.explicit_model_type.empty()) {
    config.model_config.model_type = ctx.explicit_model_type.c_str();
  }
  if (!ctx.modeling_unit.empty()) {
    config.model_config.modeling_unit = ctx.modeling_unit.c_str();
  }
  if (const auto& path = info.File("bpe_vocab"); !path.empty()) {
    config.model_config.bpe_vocab = path.c_str();
  }
  if (const auto& path = info.File("rule_fsts"); !path.empty()) {
    config.rule_fsts = path.c_str();
  }
  if (const auto& path = info.File("rule_fars"); !path.empty()) {
    config.rule_fars = path.c_str();
  }
  if (const auto& path = info.File("graph"); !path.empty()) {
    config.ctc_fst_decoder_config.graph = path.c_str();
    config.ctc_fst_decoder_config.max_active =
        JsonInt(vinput::json::Object(recognizer_cfg, "ctc_fst_decoder_config"), "max_active", 3000);
  }
  if (const auto& path = info.File("hr_lexicon"); !path.empty()) {
    config.hr.lexicon = path.c_str();
  }
  if (const auto& path = info.File("hr_rule_fsts"); !path.empty()) {
    config.hr.rule_fsts = path.c_str();
  }
}

void ResolveHotwordsBuffer(const ModelInfo& info, const AsrConfig& asr_config,
                           StreamingRecognizerConfigContext& ctx) {
  if (!asr_config.hotwords_file.empty() && !info.supports_hotwords) {
    ctx.hotword_warnings.push_back(fmt::sprintf(
        _("model family '%s' does not support hotwords; recognition will continue without them"),
        info.family));
    return;
  }
  const bool provider_hotwords_configured =
      info.supports_hotwords && !asr_config.hotwords_file.empty();
  if (provider_hotwords_configured && !IsTransducerHotwordFamily(info.family)) {
    ctx.hotword_warnings.push_back(fmt::sprintf(_("model family '%s' does not expose streaming ASR "
                                                  "hotwords in sherpa-onnx; recognition will "
                                                  "continue without them"),
                                                info.family));
    return;
  }

  if (!info.supports_hotwords || !IsTransducerHotwordFamily(info.family)) {
    return;
  }

  const auto& selected_hotwords_file =
      !asr_config.hotwords_file.empty() ? asr_config.hotwords_file : info.File("hotwords_file");
  if (!selected_hotwords_file.empty()) {
    auto loaded = LoadTransducerHotwordsForModel(info, selected_hotwords_file);
    if (!loaded) {
      ctx.hotword_warnings.push_back(std::move(loaded).error());
      return;
    }
    ctx.normalized_transducer_hotwords = std::move(loaded->hotwords);
    ctx.hotword_warnings = std::move(loaded->warnings);
    return;
  }
  if (!ctx.hotwords_buf.empty()) {
    std::string error;
    if (!ValidateTransducerHotwordAssets(info, &error)) {
      ctx.hotword_warnings.push_back(std::move(error));
      return;
    }
    ctx.use_hotwords_buf = true;
  }
}

void ApplyHotwordsConfig(const StreamingRecognizerConfigContext& ctx,
                         SherpaOnnxOnlineRecognizerConfig& config) {
  if (!ctx.normalized_transducer_hotwords.empty()) {
    config.hotwords_buf = ctx.normalized_transducer_hotwords.c_str();
    config.hotwords_buf_size = static_cast<int32_t>(ctx.normalized_transducer_hotwords.size());
    config.decoding_method = "modified_beam_search";
    return;
  }
  if (ctx.use_hotwords_buf) {
    config.hotwords_buf = ctx.hotwords_buf.c_str();
    config.hotwords_buf_size = static_cast<int32_t>(ctx.hotwords_buf.size());
    config.decoding_method = "modified_beam_search";
  }
}

void ConfigureHotwords(const ModelInfo& info, const AsrConfig& asr_config,
                       StreamingRecognizerConfigContext& ctx,
                       SherpaOnnxOnlineRecognizerConfig& config) {
  ResolveHotwordsBuffer(info, asr_config, ctx);
  if (!ctx.hotword_warnings.empty()) {
    config.model_config.modeling_unit = "cjkchar";
    config.model_config.bpe_vocab = nullptr;
  }
  ApplyHotwordsConfig(ctx, config);
}

bool ConfigureModelFamily(const ModelInfo& info, SherpaOnnxOnlineRecognizerConfig& config,
                          std::string* error) {
  if (info.family == "transducer") {
    config.model_config.transducer.encoder = info.File("encoder").c_str();
    config.model_config.transducer.decoder = info.File("decoder").c_str();
    config.model_config.transducer.joiner = info.File("joiner").c_str();
    return true;
  }
  if (info.family == "zipformer2_ctc") {
    config.model_config.zipformer2_ctc.model = info.File("model").c_str();
    return true;
  }
  if (info.family == "paraformer") {
    config.model_config.paraformer.encoder = info.File("encoder").c_str();
    config.model_config.paraformer.decoder = info.File("decoder").c_str();
    return true;
  }
  if (info.family == "nemo_ctc") {
    config.model_config.nemo_ctc.model = info.File("model").c_str();
    return true;
  }
  if (info.family == "t_one_ctc") {
    config.model_config.t_one_ctc.model = info.File("model").c_str();
    return true;
  }
  if (error != nullptr) {
    *error = fmt::sprintf(_("Unsupported sherpa-streaming model family '%s'"), info.family);
  }
  return false;
}

class SherpaStreamingBackend : public AsrBackend {
public:
  SherpaStreamingBackend(ModelInfo model_info, AsrConfig asr_config, std::string provider_id,
                         vinput::notify::NotificationSink notification_sink)
      : model_info_(std::move(model_info)), asr_config_(std::move(asr_config)),
        provider_id_(std::move(provider_id)), notification_sink_(std::move(notification_sink)) {}

  SherpaStreamingBackend(const SherpaStreamingBackend&) = delete;
  SherpaStreamingBackend& operator=(const SherpaStreamingBackend&) = delete;
  SherpaStreamingBackend(SherpaStreamingBackend&&) = delete;
  SherpaStreamingBackend& operator=(SherpaStreamingBackend&&) = delete;

  ~SherpaStreamingBackend() override = default;

  [[nodiscard]] BackendDescriptor Describe() const override {
    BackendDescriptor descriptor;
    descriptor.provider_id = provider_id_;
    descriptor.provider_type = vinput::asr::kLocalProviderType;
    descriptor.backend_id = "sherpa-streaming";
    descriptor.capabilities.audio_delivery_mode = AudioDeliveryMode::Chunked;
    descriptor.capabilities.supports_streaming = true;
    descriptor.capabilities.supports_partial_results = true;
    descriptor.capabilities.supports_hotwords = model_info_.supports_hotwords;
    descriptor.capabilities.supports_token_timestamps = model_info_.supports_token_timestamps;
    return descriptor;
  }

  std::unique_ptr<RecognitionSession> CreateSession(std::string* error) override {
    const std::scoped_lock lock(recognizer_mutex_);
    if (!InitializeRecognizerLocked(error) || !recognizer_.has_value() || !recognizer_->Valid()) {
      return nullptr;
    }

    auto stream = recognizer_->CreateStream();
    if (!stream.Valid()) {
      if (error != nullptr) {
        *error = _("failed to create sherpa-streaming stream");
      }
      return nullptr;
    }

    if (error != nullptr) {
      error->clear();
    }
    return std::make_unique<SherpaStreamingSession>(&*recognizer_, std::move(stream),
                                                    model_info_.family == "paraformer");
  }

  bool Warmup(std::string* error) override {
    const std::scoped_lock lock(recognizer_mutex_);
    if (!InitializeRecognizerLocked(error) || !recognizer_.has_value() || !recognizer_->Valid()) {
      return false;
    }
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

private:
  bool InitializeRecognizerLocked(std::string* error) {
    if (recognizer_.has_value() && recognizer_->Valid()) {
      ClearError(error);
      return true;
    }

    StreamingRecognizerConfigContext ctx;

    SherpaOnnxOnlineRecognizerConfig config = {};
    ConfigureCommonSettings(model_info_, asr_config_, ctx, config);

    ConfigureHotwords(model_info_, asr_config_, ctx, config);

    if (!ConfigureModelFamily(model_info_, config, error)) {
      return false;
    }

    auto recognizer = sherpa::OnlineRecognizer::Create(config);
    if (!recognizer.has_value()) {
      SetError(error,
               fmt::sprintf(_("failed to create sherpa-streaming recognizer for family '%s'"),
                            model_info_.family));
      return false;
    }

    recognizer_ = std::move(recognizer);
    NotifyLocalAsrWarnings(ctx.hotword_warnings, notification_sink_);

    VLOG_INFO(
        "sherpa-onnx streaming ASR initialized successfully (family: {}, lang: {}, threads: {})",
        model_info_.family, asr_config_.language, config.model_config.num_threads);

    WarmupRecognizerLocked();

    ClearError(error);
    return true;
  }

  void WarmupRecognizerLocked() {
    if (!recognizer_.has_value() || !recognizer_->Valid()) {
      return;
    }

    auto stream = recognizer_->CreateStream();
    if (!stream.Valid()) {
      VLOG_WARN("streaming warmup skipped (stream create failed)");
      return;
    }

    std::vector<float> silence(16000 / 5, 0.0F);
    stream.AcceptWaveform(16000, silence.data(), static_cast<int32_t>(silence.size()));
    while (recognizer_->IsReady(stream)) {
      recognizer_->Decode(stream);
    }
    stream.InputFinished();
    while (recognizer_->IsReady(stream)) {
      recognizer_->Decode(stream);
    }

    VLOG_DEBUG("streaming recognizer warmup completed");
  }

  ModelInfo model_info_;
  AsrConfig asr_config_;
  std::string provider_id_;
  vinput::notify::NotificationSink notification_sink_;
  std::mutex recognizer_mutex_;
  std::optional<sherpa::OnlineRecognizer> recognizer_;
};

} // namespace

std::unique_ptr<AsrBackend>
CreateSherpaStreamingBackend(const LocalAsrProvider& provider, LocalAsrModelContext context,
                             std::string* error,
                             vinput::notify::NotificationSink notification_sink) {
  context.asr_config.vad_enabled = false;
  context.asr_config.vad_model_path.clear();

  if (error != nullptr) {
    error->clear();
  }
  return std::make_unique<SherpaStreamingBackend>(context.info, std::move(context.asr_config),
                                                  provider.id, std::move(notification_sink));
}

} // namespace vinput::daemon::asr
