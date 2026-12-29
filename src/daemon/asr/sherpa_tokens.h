#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/utils/string_utils.h"

#include "daemon/asr/vad_segmentation.h"

namespace vinput::daemon::asr::sherpa {

struct Transcript {
  std::string text;
  std::vector<vinput::result::Token> tokens;
};

// Map decoder seconds before rounding to milliseconds so that a cut between
// two samples cannot move a token to the other side of a removed silence.
inline std::optional<int64_t> TokenOffset(float seconds, const VadSegment* segment) {
  const double position = std::round(static_cast<double>(seconds) * 16000.0);
  if (!std::isfinite(position) || seconds < 0 || position > std::numeric_limits<int32_t>::max()) {
    return std::nullopt;
  }
  const auto sample = static_cast<std::size_t>(position);
  if (segment == nullptr) {
    return static_cast<int64_t>(sample / 16);
  }
  const auto source = segment->SourceSample(sample);
  if (!source.has_value()) {
    return std::nullopt;
  }
  return static_cast<int64_t>(*source / 16);
}

// Sherpa may prefix every CJK piece with a space, even when the transcript
// contains none. Consume whitespace from the transcript itself. Never guess
// boundaries when a model rewrites non-whitespace characters.
inline std::vector<vinput::result::Token> AlignTokens(std::string_view text,
                                                      const char* const* pieces,
                                                      const float* timestamps, int32_t count,
                                                      const VadSegment* segment = nullptr) {
  if (pieces == nullptr || timestamps == nullptr || count <= 0) {
    return {};
  }
  std::vector<vinput::result::Token> tokens;
  for (int32_t i = 0; i < count; ++i) {
    if (pieces[i] == nullptr) {
      return {};
    }
    const auto piece = vinput::str::Trim(pieces[i]);
    const auto first = text.find_first_not_of(" \t\r\n");
    const auto spaces = first == std::string_view::npos ? text.size() : first;
    if (!text.substr(spaces).starts_with(piece)) {
      return {};
    }
    const auto size = spaces + piece.size();
    if (size != 0) {
      tokens.push_back({std::string(text.substr(0, size)), TokenOffset(timestamps[i], segment)});
      text.remove_prefix(size);
    }
  }
  if (!text.empty()) {
    return {};
  }
  return tokens;
}

} // namespace vinput::daemon::asr::sherpa
