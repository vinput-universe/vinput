#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "common/utils/expected.h"

struct ModelInfo;

namespace vinput::asr {

inline constexpr std::size_t kMaxHotwordDetailedWarnings = 5;
inline constexpr std::size_t kMaxHotwordWarningBytes = 256;

struct TransducerHotwordsResult {
  std::string hotwords;
  std::vector<std::string> warnings;
  std::size_t total_warnings = 0;
};

bool IsTransducerHotwordFamily(std::string_view family);
bool IsPromptHotwordFamily(std::string_view family);
bool IsSupportedTransducerUnit(std::string_view unit) noexcept;
bool RequiresBpeVocabulary(std::string_view unit) noexcept;

// Loads one entry per line and serializes it for sherpa-onnx Transducer
// contextual biasing. The user-facing per-entry score syntax is "word:3.5";
// it is normalized to sherpa-onnx's internal "word :3.5" syntax.
bool LoadTransducerHotwords(const std::string& path, std::string* hotwords, std::string* error);

// Runtime hotword preparation with file/asset checks and the pinned BPE
// workaround. If adaptation reports unmatched pieces, omit the whole batch
// with warnings. Other modeling units are encoded by sherpa-onnx.
[[nodiscard]] vinput::Expected<TransducerHotwordsResult>
LoadTransducerHotwordsForModel(const ModelInfo& info, const std::string& path);

// Loads one entry per line and serializes it as the comma-separated format used
// by FunASR Nano and Qwen3-ASR. A trailing per-entry score ("word:3.5") is
// removed because prompt-based models do not support per-entry scores.
bool LoadPromptHotwordsCsv(const std::string& path, std::string* hotwords, std::string* error);

// Validates the transducer tokenizer settings required by sherpa-onnx's
// EncodeHotwords(). Models advertising hotword support must declare the unit.
bool ValidateTransducerHotwordAssets(const ModelInfo& info, std::string* error);

} // namespace vinput::asr
