#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "config.h"
#if VINPUT_ENABLE_LOCAL_ASR
#include "daemon/asr/vad_trimmer.h"
#endif

namespace vinput::daemon::runtime {

// Consumed on the lane owner thread, never in the capture callback. Take() stops at
// the first utterance boundary, even when one drain spans several utterances.
class ContinuousCaptionGate {
public:
  struct Chunk {
    std::vector<int16_t> pcm;
    int64_t offset_ms = 0;
    bool finished = false;
  };

  explicit ContinuousCaptionGate(float gain);
#if VINPUT_ENABLE_LOCAL_ASR
  bool LoadSilero(const std::string& path);
#endif
  void Append(std::span<const int16_t> pcm);
  Chunk Take(bool flush = false);
  void Reset();
  [[nodiscard]] bool Speaking() const noexcept { return utterance_ != 0; }

private:
  bool Detect(std::span<const int16_t> window);
  void Consume(std::size_t count);
  void ResetDetector();

  float gain_;
#if VINPUT_ENABLE_LOCAL_ASR
  std::unique_ptr<VadTrimmer> silero_;
#endif
  std::size_t window_size_ = 320;
  std::size_t voiced_ = 0;
  std::size_t quiet_ = 0;
  std::size_t utterance_ = 0;
  std::size_t scanned_ = 0;
  int64_t offset_ = 0;
  std::vector<int16_t> pending_;
};

} // namespace vinput::daemon::runtime
