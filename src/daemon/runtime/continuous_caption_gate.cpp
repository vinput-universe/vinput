#include "daemon/runtime/continuous_caption_gate.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>

#include "config.h"
#if VINPUT_ENABLE_LOCAL_ASR
#include "daemon/asr/vad_trimmer.h"
#endif

namespace vinput::daemon::runtime {
namespace {
constexpr std::size_t kSamplesPerMs = 16;
constexpr std::size_t kPreRoll = 400 * kSamplesPerMs;
constexpr std::size_t kMaxSamples = 15000 * kSamplesPerMs;
constexpr std::size_t kSilenceMs = 1200;
#if VINPUT_ENABLE_LOCAL_ASR
constexpr std::size_t kSileroWindow = 512;
#endif
} // namespace

ContinuousCaptionGate::ContinuousCaptionGate(float gain) : gain_(gain) {}

#if VINPUT_ENABLE_LOCAL_ASR
bool ContinuousCaptionGate::LoadSilero(const std::string& path) {
  auto vad = std::make_unique<VadTrimmer>();
  VadTrimParams params;
  params.min_silence_duration = kSilenceMs / 1000.0F;
  if (!vad->Init(path, 16000, "cpu", params)) {
    return false;
  }
  silero_ = std::move(vad);
  window_size_ = kSileroWindow;
  return true;
}
#endif

bool ContinuousCaptionGate::Detect(std::span<const int16_t> window) {
  const auto scale = [this](int16_t s) {
    return std::clamp(static_cast<float>(s) * gain_ / 32768.0F, -1.0F, 1.0F);
  };
#if VINPUT_ENABLE_LOCAL_ASR
  if (silero_) {
    std::array<float, kSileroWindow> samples{};
    std::ranges::transform(window, samples.begin(), scale);
    return silero_->AcceptWindow(samples);
  }
#endif
  constexpr double kRms = 0.005;
  double energy = 0;
  for (const auto s : window) {
    const double value = scale(s);
    energy += value * value;
  }
  const bool hot = energy >= kRms * kRms * static_cast<double>(window.size());
  voiced_ = hot ? voiced_ + window.size() : 0;
  quiet_ = hot ? 0 : quiet_ + window.size();
  return utterance_ == 0 ? voiced_ >= 100 * kSamplesPerMs : quiet_ < kSilenceMs * kSamplesPerMs;
}

void ContinuousCaptionGate::Append(std::span<const int16_t> pcm) {
  pending_.insert(pending_.end(), pcm.begin(), pcm.end());
}

void ContinuousCaptionGate::Consume(std::size_t count) {
  pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(count));
  offset_ += static_cast<int64_t>(count);
  scanned_ -= count;
}

ContinuousCaptionGate::Chunk ContinuousCaptionGate::Take(bool flush) {
  Chunk chunk;
  std::size_t begin = 0;
  while (pending_.size() - scanned_ >= window_size_) {
    const bool speaking =
        Detect(std::span<const int16_t>(pending_).subspan(scanned_, window_size_));
    scanned_ += window_size_;
    if (utterance_ == 0 && !speaking) {
      continue;
    }
    if (utterance_ == 0) {
      begin = scanned_ - std::min(scanned_, kPreRoll);
      utterance_ = scanned_ - begin;
    } else {
      utterance_ += window_size_;
    }
    if (!speaking || utterance_ + window_size_ > kMaxSamples) {
      chunk.finished = true;
      break;
    }
  }
  if (utterance_ == 0) {
    Consume(scanned_ - std::min(scanned_, kPreRoll));
    return chunk;
  }
  if (flush && !chunk.finished) {
    scanned_ = pending_.size();
    chunk.finished = true;
  }
  chunk.offset_ms = (offset_ + static_cast<int64_t>(begin)) / 16;
  const auto audio = std::span<const int16_t>(pending_).subspan(begin, scanned_ - begin);
  chunk.pcm.assign(audio.begin(), audio.end());
  Consume(scanned_);
  if (chunk.finished) {
    ResetDetector();
  }
  return chunk;
}

void ContinuousCaptionGate::Reset() {
  pending_.clear();
  offset_ = 0;
  scanned_ = 0;
  ResetDetector();
}

void ContinuousCaptionGate::ResetDetector() {
  utterance_ = voiced_ = quiet_ = 0;
#if VINPUT_ENABLE_LOCAL_ASR
  if (silero_) {
    silero_->Reset();
  }
#endif
}

} // namespace vinput::daemon::runtime
