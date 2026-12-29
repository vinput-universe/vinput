#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

#include "daemon/asr/sherpa_tokens.h"
#include "daemon/asr/vad_segmentation.h"

namespace {
using vinput::daemon::asr::sherpa::AlignTokens;
using vinput::daemon::asr::sherpa::TokenOffset;

void Check(bool ok, int line) {
  if (!ok) {
    std::cerr << "Token alignment failed at line " << line << '\n';
    std::abort();
  }
}

void TestMixedText() {
  const char* const pieces[] = {" 昨", " 天", " ", "M", "on", "da", "y", " ,", " today"};
  constexpr float times[] = {0.96F, 1.28F, 2.2F, 2.24F, 2.32F, 2.56F, 2.84F, 3.64F, 4.12F};
  const std::string text = "昨天 Monday, today";
  const auto tokens = AlignTokens(text, pieces, times, 9);
  Check(tokens.size() == 9, __LINE__);
  Check(tokens[2].text == " " && tokens[4].text == "on" && tokens[4].offset_ms == 2320, __LINE__);
  std::string joined;
  for (const auto& token : tokens) {
    joined += token.text;
  }
  Check(joined == text, __LINE__);
  Check(AlignTokens("昨天 Tuesday", pieces, times, 9).empty(), __LINE__);
  Check(AlignTokens(text, pieces, nullptr, 9).empty(), __LINE__);
  Check(AlignTokens(text, nullptr, times, 9).empty(), __LINE__);
}

void TestOffsets() {
  const VadSegment segment{.samples = {}, .ranges = {{8000, 3200}, {32000, 6400}}};
  Check(TokenOffset(0.0F, &segment) == 500, __LINE__);
  Check(TokenOffset(0.2F, &segment) == 2000, __LINE__);
  Check(!TokenOffset(0.6F, &segment).has_value(), __LINE__);
  Check(!TokenOffset(-0.1F, nullptr).has_value(), __LINE__);
  Check(!TokenOffset(std::numeric_limits<float>::quiet_NaN(), nullptr).has_value(), __LINE__);
}
} // namespace

int main() {
  TestMixedText();
  TestOffsets();
  return 0;
}
