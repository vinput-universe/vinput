#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#include "common/utils/expected.h"

struct ModelInfo;

namespace vinput::asr {

struct HotwordIssue {
  std::size_t line = 0;
  std::string text;
  std::string reason;
};

struct HotwordValidationResult {
  std::size_t entry_count = 0;
  std::vector<HotwordIssue> issues;
};

struct TransducerHotwordsResult {
  std::string hotwords;
  std::vector<std::string> warnings;
  std::vector<HotwordIssue> issues;
};

bool IsTransducerHotwordFamily(std::string_view family);
bool IsPromptHotwordFamily(std::string_view family);
bool IsSupportedTransducerUnit(std::string_view unit) noexcept;
bool RequiresBpeVocabulary(std::string_view unit) noexcept;

// Check edited hotwords against a model without loading weights. Line 0 in an
// issue denotes a model-level limitation/configuration error.
[[nodiscard]] vinput::Expected<HotwordValidationResult>
ValidateHotwordContent(const ModelInfo& info, std::string_view content);
[[nodiscard]] vinput::Expected<HotwordValidationResult>
ValidateHotwordFile(const ModelInfo& info, const std::string& path);

// Loads one entry per line and serializes it for sherpa-onnx Transducer
// contextual biasing. The user-facing per-entry score syntax is "word:3.5";
// it is normalized to sherpa-onnx's internal "word :3.5" syntax.
bool LoadTransducerHotwords(const std::string& path, std::string* hotwords, std::string* error);

// Loads transducer hotwords and validates transducer tokenizer assets for `info`
// in a single pass. Under modeling_unit="bpe", connected CJK words that cannot
// be segmented without <unk> are split at ideograph boundaries. If any entry is
// unencodable, `hotwords` stays empty and issues/warnings identify the entries.
// cjkchar uses the model token table with sherpa-onnx's word merging rules;
// other accepted units return an explicit inability-to-validate diagnostic.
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
