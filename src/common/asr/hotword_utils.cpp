#include "common/asr/hotword_utils.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fast_float/fast_float.h>
#include <filesystem>
#include <fmt/printf.h>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unicodelib.h>
#include <unicodelib_encodings.h>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/asr/bpe_vocab_exporter.h"
#include "common/asr/model_manager.h"
#include "common/i18n.h"
#include "common/json/json_access.h"
#include "common/utils/expected.h"
#include "common/utils/file_utils.h"
#include "common/utils/string_utils.h"

namespace vinput::asr {

namespace {

constexpr std::uintmax_t kMaxHotwordFileBytes = 1024ULL * 1024ULL;

bool SetError(std::string* error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
  return false;
}

struct ScorePrefix {
  std::string_view digits;
  bool is_hex = false;
  bool is_negative = false;
};

std::optional<ScorePrefix> StripScorePrefix(std::string_view value) noexcept {
  if (value.empty()) {
    return std::nullopt;
  }
  std::string_view digits = value;
  bool is_negative = false;
  if (digits.starts_with('+') || digits.starts_with('-')) {
    is_negative = digits.starts_with('-');
    digits.remove_prefix(1);
    if (digits.empty() || digits.starts_with('+') || digits.starts_with('-')) {
      return std::nullopt;
    }
  }
  bool is_hex = false;
  if (digits.starts_with("0x") || digits.starts_with("0X")) {
    digits.remove_prefix(2);
    is_hex = true;
  }
  return ScorePrefix{.digits = digits, .is_hex = is_hex, .is_negative = is_negative};
}

int HexDigitValue(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  return -1;
}

std::optional<int> ParseHexExponent(std::string_view suffix) noexcept {
  if (suffix.empty()) {
    return std::nullopt;
  }
  if (suffix.front() == '+') {
    suffix.remove_prefix(1);
    if (suffix.empty() || suffix.front() == '+' || suffix.front() == '-') {
      return std::nullopt;
    }
  }
  int exp = 0;
  const auto [ptr, ec] = std::from_chars(suffix.data(), suffix.data() + suffix.size(), exp);
  if (ec != std::errc{} || ptr != suffix.data() + suffix.size()) {
    return std::nullopt;
  }
  return exp;
}

struct HexMantissa {
  std::uint64_t significand = 0;
  int hex_digits = 0;
  long long exp_offset = 0;
};

void AccumulateHexDigit(HexMantissa& state, int nibble, bool seen_dot) noexcept {
  // 13 hex digits = up to 52 bits, fitting losslessly in IEEE 754 double (53-bit significand)
  // so sticky-bit rounding to float never suffers from intermediate double-rounding.
  constexpr int kMaxKeptHexDigits = 13;
  if (state.significand == 0) {
    if (nibble == 0) {
      if (seen_dot) {
        state.exp_offset -= 4;
      }
      return;
    }
    state.significand = static_cast<std::uint64_t>(nibble);
    state.hex_digits = 1;
    if (seen_dot) {
      state.exp_offset -= 4;
    }
    return;
  }
  if (state.hex_digits < kMaxKeptHexDigits) {
    state.significand = (state.significand << 4) | static_cast<std::uint64_t>(nibble);
    ++state.hex_digits;
    if (seen_dot) {
      state.exp_offset -= 4;
    }
    return;
  }
  if (!seen_dot) {
    state.exp_offset += 4;
  }
  if (nibble != 0) {
    state.significand |= 1ULL;
  }
}

std::optional<HexMantissa> ParseHexMantissa(std::string_view mantissa_str) noexcept {
  HexMantissa state;
  bool seen_dot = false;
  bool seen_digit = false;
  for (const char ch : mantissa_str) {
    if (ch == '.') {
      if (seen_dot) {
        return std::nullopt;
      }
      seen_dot = true;
      continue;
    }
    const int nibble = HexDigitValue(ch);
    if (nibble < 0) {
      return std::nullopt;
    }
    seen_digit = true;
    AccumulateHexDigit(state, nibble, seen_dot);
  }
  if (!seen_digit) {
    return std::nullopt;
  }
  return state;
}

std::optional<float> ParseHexFloat(std::string_view digits) noexcept {
  if (digits.empty()) {
    return std::nullopt;
  }
  const auto exp_pos = digits.find_first_of("pP");
  const std::string_view mantissa_str = digits.substr(0, exp_pos);
  int exp = 0;
  if (exp_pos != std::string_view::npos) {
    const auto parsed_exp = ParseHexExponent(digits.substr(exp_pos + 1));
    if (!parsed_exp) {
      return std::nullopt;
    }
    exp = *parsed_exp;
  }

  const auto mantissa = ParseHexMantissa(mantissa_str);
  if (!mantissa) {
    return std::nullopt;
  }
  if (mantissa->significand == 0) {
    return 0.0F;
  }

  const int msb_bit = 63 - std::countl_zero(mantissa->significand);
  const long long total_exp = static_cast<long long>(exp) + mantissa->exp_offset;
  const long long norm_exp = total_exp + static_cast<long long>(msb_bit);
  if (norm_exp >= 128 || norm_exp < -151) {
    return std::nullopt;
  }
  const auto result = static_cast<float>(
      std::ldexp(static_cast<double>(mantissa->significand), static_cast<int>(total_exp)));
  if (!std::isfinite(result) || result == 0.0F) {
    return std::nullopt;
  }
  return result;
}

// Hotword scores are passed through to sherpa-onnx, so only plain finite
// numbers are accepted (no NaN/Inf, no locale-dependent parsing).
std::optional<float> ParseHotwordScore(std::string_view value) noexcept {
  const auto prefix = StripScorePrefix(value);
  if (!prefix) {
    return std::nullopt;
  }
  float parsed = 0.0F;
  if (prefix->is_hex) {
    const auto hex_val = ParseHexFloat(prefix->digits);
    if (!hex_val) {
      return std::nullopt;
    }
    parsed = *hex_val;
  } else {
    const auto [end, ec] = fast_float::from_chars(
        prefix->digits.data(), prefix->digits.data() + prefix->digits.size(), parsed);
    if (ec != std::errc{} || end != prefix->digits.data() + prefix->digits.size() ||
        !std::isfinite(parsed)) {
      return std::nullopt;
    }
  }
  return prefix->is_negative ? -parsed : parsed;
}

struct Utf8Validation {
  bool valid = true;
  size_t error_offset = 0;
  const char* error_reason = nullptr;
};

// Hotword files must be well-formed UTF-8 without embedded NULs or control
// characters, because the text is forwarded verbatim to the ASR engine.
Utf8Validation ValidateHotwordText(std::string_view text) noexcept {
  size_t offset = 0;
  while (offset < text.size()) {
    size_t bytes = 0;
    char32_t cp = 0;
    if (!unicode::utf8::decode_codepoint(text.data() + offset, text.size() - offset, bytes, cp)) {
      return {.valid = false, .error_offset = offset, .error_reason = "invalid UTF-8 sequence"};
    }
    if (cp == 0) {
      return {
          .valid = false, .error_offset = offset, .error_reason = "embedded NUL is not allowed"};
    }
    const bool is_ascii_whitespace = (cp == '\t' || cp == '\n' || cp == '\r');
    if (!is_ascii_whitespace &&
        (unicode::general_category(cp) == unicode::GeneralCategory::Cc || cp < 0x20)) {
      return {.valid = false,
              .error_offset = offset,
              .error_reason = "control character is not allowed"};
    }
    offset += bytes;
  }
  return {.valid = true, .error_offset = 0, .error_reason = nullptr};
}

constexpr bool IsHotwordWhitespace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

bool CheckHotwordFileMetadata(const std::filesystem::path& file_path, std::string* error) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(file_path, ec) || ec) {
    return SetError(error, "hotwords file is not a regular file: " + file_path.string());
  }
  const auto size = std::filesystem::file_size(file_path, ec);
  if (ec) {
    return SetError(error, "failed to inspect hotwords file '" + file_path.string() +
                               "': " + ec.message());
  }
  if (size > kMaxHotwordFileBytes) {
    return SetError(error, "hotwords file exceeds 1 MiB limit: " + file_path.string());
  }
  return true;
}

bool ValidateLoadedHotwordContent(std::string_view text, const std::string& path,
                                  std::string* error) {
  if (text.size() > kMaxHotwordFileBytes) {
    return SetError(error, "hotwords file exceeds 1 MiB limit: " + path);
  }
  const auto utf8_res = ValidateHotwordText(text);
  if (!utf8_res.valid) {
    return SetError(error, "invalid hotwords file at byte " +
                               std::to_string(utf8_res.error_offset) + ": " +
                               utf8_res.error_reason);
  }
  return true;
}

bool ReadHotwordFile(const std::string& path, std::string* content, std::string* error) {
  if (path.empty()) {
    if (content != nullptr) {
      content->clear();
    }
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }

  const std::filesystem::path file_path(path);
  if (!CheckHotwordFileMetadata(file_path, error)) {
    return false;
  }

  auto read_res = vinput::file::ReadTextFile(file_path, kMaxHotwordFileBytes + 1);
  if (!read_res) {
    return SetError(error, "failed to read hotwords file: " + path);
  }

  if (!ValidateLoadedHotwordContent(*read_res, path, error)) {
    return false;
  }

  if (content != nullptr) {
    *content = std::move(*read_res);
  }
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

struct HotwordEntry {
  std::string text;
  std::string score;
  std::size_t line = 0;
};

bool IsValidScore(std::string_view value) {
  return ParseHotwordScore(value).has_value();
}

bool LooksLikeScore(std::string_view value) {
  if (value.empty()) {
    return true;
  }
  const auto first = static_cast<unsigned char>(value.front());
  if ((first >= '0' && first <= '9') || first == '+' || first == '-' || first == '.') {
    return true;
  }

  return vinput::str::EqualsIgnoreCase(value, "nan") ||
         vinput::str::StartsWithIgnoreCase(value, "nan(") ||
         vinput::str::EqualsIgnoreCase(value, "inf") ||
         vinput::str::EqualsIgnoreCase(value, "infinity");
}

bool HasSpaceBeforeAnyColon(std::string_view line) noexcept {
  for (std::size_t i = 1; i < line.size(); ++i) {
    if (line[i] == ':' && IsHotwordWhitespace(line[i - 1])) {
      return true;
    }
  }
  return false;
}

bool ParseColonHotwordEntry(std::string_view raw_text, std::string_view raw_score,
                            std::string_view line, HotwordEntry* entry, std::string* error) {
  const std::string_view score = vinput::str::Trim(raw_score);
  const std::string_view text = vinput::str::Trim(raw_text);
  const bool has_whitespace =
      (!raw_text.empty() && IsHotwordWhitespace(raw_text.back())) || (raw_score != score);

  if (has_whitespace) {
    return SetError(error,
                    "invalid hotword score; use 'word:3.5' without spaces: " + std::string(line));
  }

  if (IsValidScore(score)) {
    if (text.empty()) {
      return SetError(error, "hotword score has no preceding word or phrase: " + std::string(line));
    }
    entry->text = std::string(text);
    entry->score = std::string(score);
    return true;
  }

  if (LooksLikeScore(score)) {
    return SetError(error,
                    "invalid hotword score; use 'word:3.5' without spaces: " + std::string(line));
  }

  entry->text = std::string(line);
  entry->score.clear();
  return true;
}

bool ParseHotwordEntry(std::string_view raw_line, HotwordEntry* entry, std::string* error) {
  const std::string_view line = vinput::str::Trim(raw_line);
  if (line.empty()) {
    entry->text.clear();
    entry->score.clear();
    return true;
  }

  if (HasSpaceBeforeAnyColon(line)) {
    return SetError(error,
                    "invalid hotword score; use 'word:3.5' without spaces: " + std::string(line));
  }

  const auto pair = vinput::str::RSplitOnce(line, ':');
  if (!pair) {
    entry->text = std::string(line);
    entry->score.clear();
    return true;
  }

  return ParseColonHotwordEntry(pair->first, pair->second, line, entry, error);
}

bool LoadHotwordEntriesFromContent(std::string_view content, std::vector<HotwordEntry>* entries,
                                   std::string* error) {
  entries->clear();
  const auto lines = vinput::str::SplitLines(content);
  entries->reserve(lines.size());
  std::size_t line_number = 0;
  for (const std::string_view line : lines) {
    ++line_number;
    HotwordEntry entry;
    std::string entry_error;
    if (!ParseHotwordEntry(line, &entry, &entry_error)) {
      if (error != nullptr) {
        *error = "line " + std::to_string(line_number) + ": " + std::move(entry_error);
      }
      return false;
    }
    if (!entry.text.empty()) {
      entry.line = line_number;
      entries->push_back(std::move(entry));
    }
  }
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

bool LoadHotwordEntries(const std::string& path, std::vector<HotwordEntry>* entries,
                        std::string* error) {
  std::string content;
  if (!ReadHotwordFile(path, &content, error)) {
    return false;
  }
  return LoadHotwordEntriesFromContent(content, entries, error);
}

constexpr bool IsSupportedTransducerUnit(std::string_view unit) noexcept {
  return unit == "cjkchar" || unit == "bpe" || unit == "bbpe" || unit == "cjkchar+bpe";
}

constexpr bool RequiresBpeVocabulary(std::string_view unit) noexcept {
  return unit == "bpe" || unit == "bbpe" || unit == "cjkchar+bpe";
}

bool ValidateTransducerBpeAsset(const ModelInfo& info, std::string_view modeling_unit,
                                std::string* error) {
  const std::string bpe_vocab = info.File("bpe_vocab");
  std::error_code ec;
  if (bpe_vocab.empty() || !std::filesystem::is_regular_file(bpe_vocab, ec)) {
    return SetError(error,
                    "modeling_unit '" + std::string(modeling_unit) + "' requires model.bpe_vocab");
  }
  auto valid_res = ValidateBpeVocabulary(bpe_vocab);
  if (!valid_res) {
    return SetError(error, valid_res.error());
  }
  return true;
}

std::vector<std::string_view> SplitWhitespaceTokens(std::string_view text) {
  std::vector<std::string_view> tokens;
  std::size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && IsHotwordWhitespace(text[i])) {
      ++i;
    }
    if (i >= text.size()) {
      break;
    }
    const std::size_t start = i;
    while (i < text.size() && !IsHotwordWhitespace(text[i])) {
      ++i;
    }
    tokens.push_back(text.substr(start, i - start));
  }
  return tokens;
}

// Splits `word` around single UTF-8 characters that exist in the BPE vocabulary
// only with a leading word-boundary prefix ("▁"), keeping all other contiguous
// characters (e.g. Latin subwords) intact. Literal ':' is never isolated so it
// cannot be misparsed by sherpa-onnx as a boosting score prefix.
std::vector<std::string_view> SplitWordByVocabBoundaries(std::string_view word,
                                                         const vinput::asr::BpeVocabIndex& vocab) {
  std::vector<std::string_view> parts;
  std::size_t offset = 0;
  std::size_t run_start = 0;
  bool in_run = false;

  while (offset < word.size()) {
    std::size_t bytes = 0;
    char32_t cp = 0;
    if (!unicode::utf8::decode_codepoint(word.data() + offset, word.size() - offset, bytes, cp) ||
        bytes == 0) {
      parts.push_back(word);
      return parts;
    }
    const std::string_view ch = word.substr(offset, bytes);
    if (ch != ":" && vocab.IsWordBoundaryOnlyChar(ch)) {
      if (in_run) {
        parts.push_back(word.substr(run_start, offset - run_start));
        in_run = false;
      }
      parts.push_back(ch);
    } else if (!in_run) {
      run_start = offset;
      in_run = true;
    }
    offset += bytes;
  }
  if (in_run) {
    parts.push_back(word.substr(run_start, word.size() - run_start));
  }
  return parts;
}

bool HasColonPrefixedPart(const std::vector<std::string_view>& parts) noexcept {
  return std::ranges::any_of(parts, [](std::string_view part) { return part.starts_with(':'); });
}

void AppendUnencodableWarning(std::string_view original_text,
                              const std::vector<std::string_view>& unencodable,
                              std::vector<std::string>* warnings) {
  if (unencodable.empty() || warnings == nullptr) {
    return;
  }
  const std::string original(original_text);
  const std::string unmatched = vinput::str::Join(unencodable, " ");
  warnings->push_back(
      fmt::sprintf(_("Hotword '%s' cannot be fully encoded by BPE vocabulary (unmatched: %s); "
                     "hotwords will be disabled for this model"),
                   original.c_str(), unmatched.c_str()));
}

void AdaptBpeWord(std::string_view word, const vinput::asr::BpeVocabIndex& vocab,
                  std::vector<std::string_view>& out, std::vector<std::string_view>& unencodable) {
  if (vocab.CanSegmentWord(word)) {
    out.push_back(word);
    return;
  }
  const auto parts = SplitWordByVocabBoundaries(word, vocab);
  if (HasColonPrefixedPart(parts)) {
    out.push_back(word);
    unencodable.push_back(word);
    return;
  }
  for (const std::string_view part : parts) {
    out.push_back(part);
    if (!vocab.CanSegmentWord(part)) {
      unencodable.push_back(part);
    }
  }
}

void ValidatePretokenizedPieces(std::string_view text, const vinput::asr::BpeVocabIndex& vocab,
                                std::vector<std::string>* warnings) {
  std::vector<std::string_view> missing;
  for (const std::string_view token : SplitWhitespaceTokens(text)) {
    if (!vocab.ContainsPiece(token)) {
      missing.push_back(token);
    }
  }
  AppendUnencodableWarning(text, missing, warnings);
}

std::string AdaptHotwordTextForBpe(std::string_view text, const vinput::asr::BpeVocabIndex& vocab,
                                   std::vector<std::string>* warnings) {
  static constexpr std::string_view kPretokenizedPrefix = "\xe2\x96\x81";
  if (text.starts_with(kPretokenizedPrefix)) {
    ValidatePretokenizedPieces(text, vocab, warnings);
    return std::string(text);
  }

  const auto words = SplitWhitespaceTokens(text);
  if (words.empty()) {
    return {};
  }

  std::vector<std::string_view> adapted;
  std::vector<std::string_view> unencodable;
  adapted.reserve(words.size());
  for (const std::string_view word : words) {
    AdaptBpeWord(word, vocab, adapted, unencodable);
  }

  AppendUnencodableWarning(text, unencodable, warnings);
  return vinput::str::Join(adapted, " ");
}

void SerializeTransducerHotwords(const std::vector<HotwordEntry>& entries, std::string* hotwords) {
  size_t total_size = 0;
  for (const auto& entry : entries) {
    total_size += entry.text.size() + 1;
    if (!entry.score.empty()) {
      total_size += 2 + entry.score.size();
    }
  }

  hotwords->clear();
  hotwords->reserve(total_size);
  for (const auto& entry : entries) {
    *hotwords += entry.text;
    if (!entry.score.empty()) {
      // sherpa-onnx expects the score as a separate trailing token.
      *hotwords += " :" + entry.score;
    }
    hotwords->push_back('\n');
  }
}

} // namespace

bool IsTransducerHotwordFamily(std::string_view family) {
  return family == "transducer" || family == "nemo_transducer";
}

bool IsPromptHotwordFamily(std::string_view family) {
  return family == "funasr_nano" || family == "qwen3_asr";
}

bool LoadTransducerHotwords(const std::string& path, std::string* hotwords, std::string* error) {
  std::vector<HotwordEntry> entries;
  if (!LoadHotwordEntries(path, &entries, error)) {
    return false;
  }
  SerializeTransducerHotwords(entries, hotwords);
  return true;
}

namespace {

vinput::Expected<std::unordered_set<std::string>> ParseModelTokens(std::string_view content,
                                                                   const std::string& path) {
  std::unordered_set<std::string> tokens;
  for (const auto line : vinput::str::SplitLines(content)) {
    const auto fields = SplitWhitespaceTokens(line);
    if (fields.empty()) {
      continue;
    }
    const auto id_text = fields.back();
    int id = -1;
    const auto [end, ec] = std::from_chars(id_text.data(), id_text.data() + id_text.size(), id);
    if (fields.size() > 2 || ec != std::errc{} || end != id_text.data() + id_text.size() ||
        id < 0) {
      return vinput::UnexpectedError("cannot validate hotwords: malformed model.tokens: " + path);
    }
    // sherpa-onnx ReadTokens treats an ID-only line as the space symbol.
    tokens.emplace(fields.size() == 1 ? " " : fields.front());
  }
  if (tokens.empty()) {
    return vinput::UnexpectedError("cannot validate hotwords: empty model.tokens");
  }
  return tokens;
}

vinput::Expected<std::unordered_set<std::string>> LoadModelTokens(const ModelInfo& info) {
  const auto& path = info.File("tokens");
  if (!info.tokens_buf.empty()) {
    return ParseModelTokens(info.tokens_buf, path);
  }
  if (path.empty()) {
    return vinput::UnexpectedError("cannot validate hotwords: missing model.tokens");
  }
  constexpr std::size_t kMaxTokenFileBytes = 256ULL * 1024ULL * 1024ULL;
  auto content = vinput::file::ReadTextFile(path, kMaxTokenFileBytes + 1);
  if (!content || content->size() > kMaxTokenFileBytes) {
    return vinput::UnexpectedError("cannot validate hotwords: failed to read model.tokens: " +
                                   path);
  }
  return ParseModelTokens(*content, path);
}

bool IsCjkcharWordCharacter(std::string_view ch) {
  // Match v2.0.3 text-utils.cc MergeCharactersIntoWords: ASCII runs (including
  // apostrophes) and its German/Spanish/French diacritics merge; other UTF-8
  // characters, including CJK and punctuation, are separate symbols.
  if (ch.size() == 1) {
    return ch == "'" || std::ispunct(static_cast<unsigned char>(ch.front())) == 0;
  }
  constexpr std::string_view kMergedDiacritics = "äöüÄÖÜßáéíóúñÁÉÍÓÚÑàèùçâêîôûëïÀÈÙÇÂÊÎÔÛËÏ";
  return ch.size() == 2 && kMergedDiacritics.find(ch) != std::string_view::npos;
}

bool CanEncodeCjkcharWord(std::string_view word, const std::unordered_set<std::string>& tokens) {
  std::size_t offset = 0;
  while (offset < word.size()) {
    const std::size_t start = offset;
    bool first = true;
    while (offset < word.size()) {
      std::size_t bytes = 0;
      char32_t cp = 0;
      if (!unicode::utf8::decode_codepoint(word.data() + offset, word.size() - offset, bytes, cp)) {
        return false;
      }
      const bool word_character = IsCjkcharWordCharacter(word.substr(offset, bytes));
      if (!first && !word_character) {
        break;
      }
      offset += bytes;
      if (!word_character) {
        break;
      }
      first = false;
    }
    if (!tokens.contains(std::string(word.substr(start, offset - start)))) {
      return false;
    }
  }
  return true;
}

vinput::Expected<void> CheckCjkcharEntries(const ModelInfo& info,
                                           const std::vector<HotwordEntry>& entries,
                                           TransducerHotwordsResult* result) {
  auto tokens = LoadModelTokens(info);
  if (!tokens) {
    return vinput::UnexpectedError(std::move(tokens).error());
  }
  for (const auto& entry : entries) {
    const auto words = SplitWhitespaceTokens(entry.text);
    const bool pretokenized =
        entry.text.starts_with("▁") && std::ranges::all_of(words, [&](std::string_view word) {
          return tokens->contains(std::string(word));
        });
    if (pretokenized || std::ranges::all_of(words, [&](std::string_view word) {
          return CanEncodeCjkcharWord(word, *tokens);
        })) {
      continue;
    }
    result->issues.push_back({.line = entry.line,
                              .text = entry.text,
                              .reason = _("cannot be encoded by the current model vocabulary")});
    result->warnings.push_back(
        fmt::sprintf(_("Hotword '%s' at line %zu cannot be encoded by the current model "
                       "vocabulary; hotwords will be disabled for this model"),
                     entry.text, entry.line));
  }
  return {};
}

vinput::Expected<void> CheckTransducerEntries(const ModelInfo& info,
                                              std::vector<HotwordEntry>& entries,
                                              TransducerHotwordsResult* result,
                                              bool report_unvalidated) {
  if (entries.empty()) {
    return {};
  }

  const std::string modeling_unit = vinput::json::String(info.model_config, "modeling_unit");
  if (modeling_unit == "cjkchar") {
    return CheckCjkcharEntries(info, entries, result);
  }
  if (modeling_unit != "bpe") {
    std::string error;
    if (!ValidateTransducerHotwordAssets(info, &error)) {
      return vinput::UnexpectedError(std::move(error));
    }
    if (report_unvalidated) {
      return vinput::UnexpectedError("cannot validate hotwords for modeling_unit '" +
                                     modeling_unit + "': encoding validation is not implemented");
    }
    return {};
  }

  const std::string bpe_vocab = info.File("bpe_vocab");
  std::error_code ec;
  if (bpe_vocab.empty() || !std::filesystem::is_regular_file(bpe_vocab, ec)) {
    return vinput::UnexpectedError("modeling_unit 'bpe' requires model.bpe_vocab");
  }
  auto vocab_res = vinput::asr::LoadBpeVocabIndex(bpe_vocab);
  if (!vocab_res) {
    return vinput::UnexpectedError(vocab_res.error());
  }
  for (auto& entry : entries) {
    const std::string original = entry.text;
    const std::size_t warning_count = result->warnings.size();
    entry.text = AdaptHotwordTextForBpe(entry.text, *vocab_res, &result->warnings);
    if (result->warnings.size() != warning_count) {
      result->issues.push_back({.line = entry.line,
                                .text = original,
                                .reason = _("cannot be encoded by the current model vocabulary")});
    }
  }
  return {};
}

} // namespace

vinput::Expected<TransducerHotwordsResult> LoadTransducerHotwordsForModel(const ModelInfo& info,
                                                                          const std::string& path) {
  std::vector<HotwordEntry> entries;
  std::string error;
  if (!LoadHotwordEntries(path, &entries, &error)) {
    return vinput::UnexpectedError(std::move(error));
  }

  TransducerHotwordsResult result;
  auto checked = CheckTransducerEntries(info, entries, &result, false);
  if (!checked) {
    return vinput::UnexpectedError(std::move(checked).error());
  }
  if (result.issues.empty()) {
    SerializeTransducerHotwords(entries, &result.hotwords);
  }
  return result;
}

vinput::Expected<HotwordValidationResult> ValidateHotwordContent(const ModelInfo& info,
                                                                 std::string_view content) {
  std::vector<HotwordEntry> entries;
  std::string error;
  if (!ValidateLoadedHotwordContent(content, "edited hotwords", &error)) {
    return vinput::UnexpectedError(std::move(error));
  }
  if (!LoadHotwordEntriesFromContent(content, &entries, &error)) {
    return vinput::UnexpectedError(std::move(error));
  }

  HotwordValidationResult result;
  result.entry_count = entries.size();
  if (entries.empty()) {
    return result;
  }
  if (!info.supports_hotwords) {
    result.issues.push_back(
        {.line = 0, .text = {}, .reason = _("the selected model does not support hotwords")});
    return result;
  }
  if (IsPromptHotwordFamily(info.family)) {
    return result;
  }
  if (!IsTransducerHotwordFamily(info.family)) {
    result.issues.push_back(
        {.line = 0,
         .text = {},
         .reason = fmt::sprintf(_("model family '%s' does not support hotwords"), info.family)});
    return result;
  }

  TransducerHotwordsResult checked;
  auto check_result = CheckTransducerEntries(info, entries, &checked, true);
  if (!check_result) {
    result.issues.push_back({.line = 0, .text = {}, .reason = std::move(check_result).error()});
    return result;
  }
  result.issues = std::move(checked.issues);
  return result;
}

vinput::Expected<HotwordValidationResult> ValidateHotwordFile(const ModelInfo& info,
                                                              const std::string& path) {
  std::string content;
  std::string error;
  if (!ReadHotwordFile(path, &content, &error)) {
    return vinput::UnexpectedError(std::move(error));
  }
  return ValidateHotwordContent(info, content);
}

bool LoadPromptHotwordsCsv(const std::string& path, std::string* hotwords, std::string* error) {
  std::vector<HotwordEntry> entries;
  if (!LoadHotwordEntries(path, &entries, error)) {
    return false;
  }

  std::vector<std::string_view> words;
  words.reserve(entries.size());
  for (const auto& entry : entries) {
    words.emplace_back(entry.text);
  }
  *hotwords = vinput::str::Join(words, ",");
  return true;
}

bool ValidateTransducerHotwordAssets(const ModelInfo& info, std::string* error) {
  const std::string modeling_unit = vinput::json::String(info.model_config, "modeling_unit");
  if (modeling_unit.empty()) {
    return SetError(error, "hotword-capable transducer is missing model.modeling_unit; "
                           "reinstall or update the model");
  }
  if (!IsSupportedTransducerUnit(modeling_unit)) {
    return SetError(error, "unsupported sherpa-onnx hotword modeling_unit '" + modeling_unit + "'");
  }

  if (RequiresBpeVocabulary(modeling_unit) &&
      !ValidateTransducerBpeAsset(info, modeling_unit, error)) {
    return false;
  }

  if (error != nullptr) {
    error->clear();
  }
  return true;
}

} // namespace vinput::asr
