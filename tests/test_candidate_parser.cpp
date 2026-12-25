#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include "daemon/postprocess/candidate_parser.h"

namespace {

void Expect(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::cerr << "Assertion failed: " << message << " at " << file << ":" << line << '\n';
    std::abort();
  }
}

#define TEST_EXPECT(cond) Expect((cond), #cond, __FILE__, __LINE__)

void TestEmptyAndInvalidInput() {
  using vinput::postprocess::ExtractCandidatesAuto;

  TEST_EXPECT(ExtractCandidatesAuto("", 3).empty());
  TEST_EXPECT(ExtractCandidatesAuto("   \n\t  \n", 3).empty());
  TEST_EXPECT(ExtractCandidatesAuto("valid text", 0).empty());
  TEST_EXPECT(ExtractCandidatesAuto("valid text", -1).empty());
}

void TestJsonObjectCandidates() {
  using vinput::postprocess::ExtractCandidatesAuto;

  constexpr const char* kJson = R"({
    "candidates": ["Option 1", "  Option 2  ", "", "Option 3"]
  })";

  const auto result = ExtractCandidatesAuto(kJson, 5);
  TEST_EXPECT(result.size() == 3);
  TEST_EXPECT(result[0] == "Option 1");
  TEST_EXPECT(result[1] == "Option 2");
  TEST_EXPECT(result[2] == "Option 3");

  // Truncation at max_candidates
  const auto truncated = ExtractCandidatesAuto(kJson, 2);
  TEST_EXPECT(truncated.size() == 2);
  TEST_EXPECT(truncated[0] == "Option 1");
  TEST_EXPECT(truncated[1] == "Option 2");

  // Empty or all-blank candidates array must return empty vector and NOT fall through
  TEST_EXPECT(ExtractCandidatesAuto(R"({"candidates": []})", 1).empty());
  TEST_EXPECT(ExtractCandidatesAuto(R"({"candidates": []})", 2).empty());
  TEST_EXPECT(ExtractCandidatesAuto(R"({"candidates": ["", "  "]})", 1).empty());
  TEST_EXPECT(ExtractCandidatesAuto(R"({"candidates": ["", "  "]})", 2).empty());
}

void TestMarkdownFencedJson() {
  using vinput::postprocess::ExtractCandidatesAuto;

  constexpr const char* kFencedJson = "```json\n"
                                      "{\"candidates\": [\"Cand A\", \"Cand B\"]}\n"
                                      "```";

  const auto result = ExtractCandidatesAuto(kFencedJson, 2);
  TEST_EXPECT(result.size() == 2);
  TEST_EXPECT(result[0] == "Cand A");
  TEST_EXPECT(result[1] == "Cand B");
}

void TestSingleCandidatePlain() {
  using vinput::postprocess::ExtractCandidatesAuto;

  const auto result = ExtractCandidatesAuto("  Direct rewritten text.  ", 1);
  TEST_EXPECT(result.size() == 1);
  TEST_EXPECT(result[0] == "Direct rewritten text.");

  // Single candidate with markdown fence
  const auto fenced = ExtractCandidatesAuto("```text\nDirect in fence\n```", 1);
  TEST_EXPECT(fenced.size() == 1);
  TEST_EXPECT(fenced[0] == "Direct in fence");
}

void TestLineStreamCandidates() {
  using vinput::postprocess::ExtractCandidatesAuto;

  constexpr const char* kLines = "First candidate\n"
                                 "\n"
                                 "Second candidate\n"
                                 "   Third candidate   \n";

  const auto result = ExtractCandidatesAuto(kLines, 3);
  TEST_EXPECT(result.size() == 3);
  TEST_EXPECT(result[0] == "First candidate");
  TEST_EXPECT(result[1] == "Second candidate");
  TEST_EXPECT(result[2] == "Third candidate");

  // Truncation
  const auto truncated = ExtractCandidatesAuto(kLines, 2);
  TEST_EXPECT(truncated.size() == 2);
  TEST_EXPECT(truncated[0] == "First candidate");
  TEST_EXPECT(truncated[1] == "Second candidate");
}

void TestBulletedAndNumberedList() {
  using vinput::postprocess::ExtractCandidatesAuto;

  constexpr const char* kBulletList = "- Option One\n"
                                      "* Option Two\n"
                                      "-   Option Three  \n";

  const auto result = ExtractCandidatesAuto(kBulletList, 3);
  TEST_EXPECT(result.size() == 3);
  TEST_EXPECT(result[0] == "Option One");
  TEST_EXPECT(result[1] == "Option Two");
  TEST_EXPECT(result[2] == "Option Three");

  constexpr const char* kNumberedList = "1. Item One\n"
                                        "2. Item Two\n"
                                        "10. Item Ten\n";

  const auto num_result = ExtractCandidatesAuto(kNumberedList, 3);
  TEST_EXPECT(num_result.size() == 3);
  TEST_EXPECT(num_result[0] == "Item One");
  TEST_EXPECT(num_result[1] == "Item Two");
  TEST_EXPECT(num_result[2] == "Item Ten");
}

void TestUtf8AndNonObjectFallback() {
  using vinput::postprocess::ExtractCandidatesAuto;

  // Plain UTF-8 CJK output (e.g. OpenCC adapter stdout) must not crash or fail.
  const auto cjk_plain = ExtractCandidatesAuto("簡體中文輸入軟體", 1);
  TEST_EXPECT(cjk_plain.size() == 1);
  TEST_EXPECT(cjk_plain[0] == "簡體中文輸入軟體");

  const auto cjk_padded = ExtractCandidatesAuto("  簡體中文  ", 1);
  TEST_EXPECT(cjk_padded.size() == 1);
  TEST_EXPECT(cjk_padded[0] == "簡體中文");

  const auto cjk_multiline_single = ExtractCandidatesAuto("第一行\n第二行", 1);
  TEST_EXPECT(cjk_multiline_single.size() == 1);
  TEST_EXPECT(cjk_multiline_single[0] == "第一行\n第二行");

  const auto cjk_lines = ExtractCandidatesAuto("你好\n世界\n第三行", 3);
  TEST_EXPECT(cjk_lines.size() == 3);
  TEST_EXPECT(cjk_lines[0] == "你好");
  TEST_EXPECT(cjk_lines[1] == "世界");
  TEST_EXPECT(cjk_lines[2] == "第三行");

  const auto mixed_scripts = ExtractCandidatesAuto("😀こんにちは안녕", 1);
  TEST_EXPECT(mixed_scripts.size() == 1);
  TEST_EXPECT(mixed_scripts[0] == "😀こんにちは안녕");

  const auto fenced_plain = ExtractCandidatesAuto("```text\n簡體中文\n```", 1);
  TEST_EXPECT(fenced_plain.size() == 1);
  TEST_EXPECT(fenced_plain[0] == "簡體中文");

  const auto fenced_json = ExtractCandidatesAuto("```json\n{\"candidates\":[\"繁體\"]}\n```", 1);
  TEST_EXPECT(fenced_json.size() == 1);
  TEST_EXPECT(fenced_json[0] == "繁體");

  const auto cjk_json = ExtractCandidatesAuto(R"({"candidates":["簡體中文輸入軟體","第二條"]})", 2);
  TEST_EXPECT(cjk_json.size() == 2);
  TEST_EXPECT(cjk_json[0] == "簡體中文輸入軟體");
  TEST_EXPECT(cjk_json[1] == "第二條");

  const auto english_prefix = ExtractCandidatesAuto("Hello 簡體", 1);
  TEST_EXPECT(english_prefix.size() == 1);
  TEST_EXPECT(english_prefix[0] == "Hello 簡體");

  // Inputs starting with '{' still hit Glaze and must fall back cleanly without aborting.
  const auto brace_utf8 = ExtractCandidatesAuto("{簡體}", 1);
  TEST_EXPECT(brace_utf8.size() == 1);
  TEST_EXPECT(brace_utf8[0] == "{簡體}");

  const auto truncated_json = ExtractCandidatesAuto(R"({"candidates":["簡體)", 1);
  TEST_EXPECT(truncated_json.size() == 1);
  TEST_EXPECT(truncated_json[0] == R"({"candidates":["簡體)");

  // Deeply nested JSON must hit max_recursive_depth_limit and fall back without stack overflow.
  // Include "candidates":["ok"] so a successful parse returns "ok" instead of falling back.
  const std::string deep_nested = std::string{R"({"a":)"} + std::string(300, '[') +
                                  std::string(300, ']') + R"(,"candidates":["ok"]})";
  const auto deep_result = ExtractCandidatesAuto(deep_nested, 1);
  TEST_EXPECT(deep_result.size() == 1);
  TEST_EXPECT(deep_result[0] == deep_nested);

  // Many sibling objects must not exhaust depth limit (verifies PR #1216 decrement).
  std::string siblings = R"({"items":[)";
  for (int i = 0; i < 400; ++i) {
    if (i > 0) {
      siblings += ',';
    }
    siblings += R"({"k":"v"})";
  }
  siblings += R"(],"candidates":["ok"]})";
  const auto sibling_result = ExtractCandidatesAuto(siblings, 1);
  TEST_EXPECT(sibling_result.size() == 1);
  TEST_EXPECT(sibling_result[0] == "ok");
}

} // namespace

int main() {
  TestEmptyAndInvalidInput();
  TestJsonObjectCandidates();
  TestMarkdownFencedJson();
  TestSingleCandidatePlain();
  TestLineStreamCandidates();
  TestBulletedAndNumberedList();
  TestUtf8AndNonObjectFallback();
  std::cout << "test_candidate_parser: all assertions passed\n";
  return 0;
}
