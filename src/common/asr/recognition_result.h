#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace vinput::result {

inline constexpr const char* kSourceRaw = "raw";
inline constexpr const char* kSourceLlm = "llm";
inline constexpr const char* kSourceAsr = "asr";
inline constexpr const char* kSourceCancel = "cancel";

// Client-only timing relative to the start of the captured utterance.
struct Token {
  std::string text;
  std::optional<int64_t> offset_ms{};
};

struct Candidate {
  std::string text;
  std::string source;
  std::vector<Token> tokens{};
};

struct Payload {
  std::string commitText;
  std::vector<Candidate> candidates;
};

std::string Serialize(const Payload& payload);
Payload Parse(std::string_view payload);

} // namespace vinput::result
