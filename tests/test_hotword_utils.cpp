#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <vector>

#include "common/asr/hotword_utils.h"
#include "common/asr/model_manager.h"
#include "common/notify/notification_bridge.h"
#include "common/utils/file_utils.h"

#include "daemon/asr/local_asr_model_loader.h"

namespace {

using namespace vinput::asr;

void AssertTrue(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::fprintf(stderr, "Assertion failed: %s at %s:%d\n", message, file, line);
    std::abort();
  }
}

#define TEST_ASSERT(cond) AssertTrue((cond), #cond, __FILE__, __LINE__)

void TestFamilyCheckers() {
  using namespace vinput::daemon::asr;

  // Transducer families
  TEST_ASSERT(IsTransducerHotwordFamily("transducer"));
  TEST_ASSERT(IsTransducerHotwordFamily("nemo_transducer"));
  TEST_ASSERT(!IsTransducerHotwordFamily("funasr_nano"));
  TEST_ASSERT(!IsTransducerHotwordFamily("qwen3_asr"));
  TEST_ASSERT(!IsTransducerHotwordFamily("whisper"));
  TEST_ASSERT(!IsTransducerHotwordFamily(""));

  TEST_ASSERT(IsSupportedTransducerUnit("cjkchar"));
  TEST_ASSERT(IsSupportedTransducerUnit("bpe"));
  TEST_ASSERT(IsSupportedTransducerUnit("bbpe"));
  TEST_ASSERT(IsSupportedTransducerUnit("cjkchar+bpe"));
  TEST_ASSERT(!IsSupportedTransducerUnit("invalid_unit"));
  TEST_ASSERT(!IsSupportedTransducerUnit(""));
  TEST_ASSERT(!RequiresBpeVocabulary("cjkchar"));
  TEST_ASSERT(RequiresBpeVocabulary("bpe"));
  TEST_ASSERT(RequiresBpeVocabulary("bbpe"));
  TEST_ASSERT(RequiresBpeVocabulary("cjkchar+bpe"));

  // Prompt families
  TEST_ASSERT(IsPromptHotwordFamily("funasr_nano"));
  TEST_ASSERT(IsPromptHotwordFamily("qwen3_asr"));
  TEST_ASSERT(!IsPromptHotwordFamily("transducer"));
  TEST_ASSERT(!IsPromptHotwordFamily("nemo_transducer"));
  TEST_ASSERT(!IsPromptHotwordFamily("whisper"));
  TEST_ASSERT(!IsPromptHotwordFamily(""));
}

void TestEmptyAndNonexistentFiles() {
  using namespace vinput::daemon::asr;

  std::string hotwords;
  std::string error;

  // Empty path string
  TEST_ASSERT(LoadTransducerHotwords("", &hotwords, &error));
  TEST_ASSERT(hotwords.empty());
  TEST_ASSERT(error.empty());

  TEST_ASSERT(LoadPromptHotwordsCsv("", &hotwords, &error));
  TEST_ASSERT(hotwords.empty());
  TEST_ASSERT(error.empty());

  // Non-existent path
  TEST_ASSERT(!LoadTransducerHotwords("/path/to/nonexistent/hotwords.txt", &hotwords, &error));
  TEST_ASSERT(!error.empty());
  TEST_ASSERT(error.find("not a regular file") != std::string::npos);

  error.clear();
  TEST_ASSERT(!LoadPromptHotwordsCsv("/path/to/nonexistent/hotwords.txt", &hotwords, &error));
  TEST_ASSERT(!error.empty());
  TEST_ASSERT(error.find("not a regular file") != std::string::npos);

  // Directory path
  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);
  TEST_ASSERT(!LoadTransducerHotwords(temp_dir->Path().string(), &hotwords, &error));
  TEST_ASSERT(error.find("not a regular file") != std::string::npos);

  // Empty regular file
  const auto empty_file = temp_dir->Path() / "empty.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(empty_file, "").has_value());

  TEST_ASSERT(LoadTransducerHotwords(empty_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords.empty());
  TEST_ASSERT(error.empty());

  TEST_ASSERT(LoadPromptHotwordsCsv(empty_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords.empty());
  TEST_ASSERT(error.empty());
}

void TestValidHotwordsParsing() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  // Simple hotwords without weights
  const auto simple_file = temp_dir->Path() / "simple.txt";
  TEST_ASSERT(
      vinput::file::AtomicWriteTextFile(simple_file, "apple\nbanana\ncherry\n").has_value());

  std::string hotwords;
  std::string error;
  TEST_ASSERT(LoadTransducerHotwords(simple_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "apple\nbanana\ncherry\n");
  TEST_ASSERT(error.empty());

  TEST_ASSERT(LoadPromptHotwordsCsv(simple_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "apple,banana,cherry");
  TEST_ASSERT(error.empty());

  // Weighted hotwords with float scores (including hex floats)
  const auto weighted_file = temp_dir->Path() / "weighted.txt";
  const std::string content =
      "alpha:2.5\nbeta:+10.0\ngamma:-1.5\ndelta:0\nhex:0x1p+2\nhexfrac:-0X1.8p+1\n";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(weighted_file, content).has_value());

  TEST_ASSERT(LoadTransducerHotwords(weighted_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords ==
              "alpha :2.5\nbeta :+10.0\ngamma :-1.5\ndelta :0\nhex :0x1p+2\nhexfrac :-0X1.8p+1\n");
  TEST_ASSERT(error.empty());

  TEST_ASSERT(LoadPromptHotwordsCsv(weighted_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "alpha,beta,gamma,delta,hex,hexfrac");
  TEST_ASSERT(error.empty());

  // Trailing fractional zeros must not overflow intermediate mantissa
  const std::string trailing_zero_hex = "0x1." + std::string(256, '0');
  const auto long_hex_file = temp_dir->Path() / "long_hex.txt";
  const auto short_hex_file = temp_dir->Path() / "short_hex.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(long_hex_file, "word:" + trailing_zero_hex + "\n")
                  .has_value());
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(short_hex_file, "word:0x1.0\n").has_value());

  std::string long_out;
  std::string short_out;
  TEST_ASSERT(LoadTransducerHotwords(long_hex_file.string(), &long_out, &error));
  TEST_ASSERT(LoadTransducerHotwords(short_hex_file.string(), &short_out, &error));
  TEST_ASSERT(long_out == "word :" + trailing_zero_hex + "\n");
  TEST_ASSERT(short_out == "word :0x1.0\n");

  std::string long_csv;
  std::string short_csv;
  TEST_ASSERT(LoadPromptHotwordsCsv(long_hex_file.string(), &long_csv, &error));
  TEST_ASSERT(LoadPromptHotwordsCsv(short_hex_file.string(), &short_csv, &error));
  TEST_ASSERT(long_csv == short_csv);

  // True zero and representable non-zero subnormals must stay valid
  const auto zero_hex_file = temp_dir->Path() / "zero_hex.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(
                  zero_hex_file, "zero:0x0." + std::string(300, '0') +
                                     "\nzeroexp:0x0p-10000\nsubmin:0x1p-149\nsubtie:0x1.000001p-150"
                                     "\nsublong:0x1000000000000001p-210\n")
                  .has_value());
  TEST_ASSERT(LoadTransducerHotwords(zero_hex_file.string(), &hotwords, &error));

  // Large integer/fractional zero runs compensated by large opposite exponents
  const auto compensated_hex_file = temp_dir->Path() / "compensated_hex.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(compensated_hex_file,
                                                "pos:0x1" + std::string(250100, '0') +
                                                    "p-1000300\nneg:0x0." +
                                                    std::string(250032, '0') + "1p+1000200\n")
                  .has_value());
  TEST_ASSERT(LoadTransducerHotwords(compensated_hex_file.string(), &hotwords, &error));

  // Mixed blank lines, whitespace trimming, and CRLF line endings
  const auto mixed_file = temp_dir->Path() / "mixed.txt";
  const std::string mixed_content = "  \r\n"
                                    "alpha:2.5\r\n"
                                    "\r\n"
                                    "  beta  \r\n"
                                    "\n"
                                    "gamma:3.0\n"
                                    "   \n";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(mixed_file, mixed_content).has_value());

  TEST_ASSERT(LoadTransducerHotwords(mixed_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "alpha :2.5\nbeta\ngamma :3.0\n");

  TEST_ASSERT(LoadPromptHotwordsCsv(mixed_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "alpha,beta,gamma");

  // UTF-8 / CJK phrases
  const auto cjk_file = temp_dir->Path() / "cjk.txt";
  const std::string cjk_content = "语音输入:5.0\n开源项目:2.0\n自然语言\n";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(cjk_file, cjk_content).has_value());

  TEST_ASSERT(LoadTransducerHotwords(cjk_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "语音输入 :5.0\n开源项目 :2.0\n自然语言\n");

  TEST_ASSERT(LoadPromptHotwordsCsv(cjk_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "语音输入,开源项目,自然语言");
}

void TestColonHandling() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  // Literal colons in terms that don't look like scores (e.g. URLs, C++ symbols)
  const auto literal_file = temp_dir->Path() / "literal.txt";
  const std::string literal_content = "https://example.com/api\nstd::vector\nprefix:suffix\n";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(literal_file, literal_content).has_value());

  std::string hotwords;
  std::string error;
  TEST_ASSERT(LoadTransducerHotwords(literal_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "https://example.com/api\nstd::vector\nprefix:suffix\n");

  TEST_ASSERT(LoadPromptHotwordsCsv(literal_file.string(), &hotwords, &error));
  TEST_ASSERT(hotwords == "https://example.com/api,std::vector,prefix:suffix");

  // Invalid: space before colon ("word :2.5")
  const auto space_before_file = temp_dir->Path() / "space_before.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(space_before_file, "word :2.5\n").has_value());
  TEST_ASSERT(!LoadTransducerHotwords(space_before_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("invalid hotword score; use 'word:3.5' without spaces") !=
              std::string::npos);

  // Invalid: space after colon ("word: 2.5")
  const auto space_after_file = temp_dir->Path() / "space_after.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(space_after_file, "word: 2.5\n").has_value());
  TEST_ASSERT(!LoadTransducerHotwords(space_after_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("invalid hotword score; use 'word:3.5' without spaces") !=
              std::string::npos);

  // Invalid: trailing colon with no score ("word:")
  const auto trailing_colon_file = temp_dir->Path() / "trailing_colon.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(trailing_colon_file, "word:\n").has_value());
  TEST_ASSERT(!LoadTransducerHotwords(trailing_colon_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("invalid hotword score; use 'word:3.5' without spaces") !=
              std::string::npos);

  // Invalid: score with no word (":2.5")
  const auto no_word_file = temp_dir->Path() / "no_word.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(no_word_file, ":2.5\n").has_value());
  TEST_ASSERT(!LoadTransducerHotwords(no_word_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("hotword score has no preceding word or phrase") != std::string::npos);
}

void TestInvalidScores() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  auto check_invalid = [&](const std::string& line) {
    const auto test_file = temp_dir->Path() / "invalid_score.txt";
    TEST_ASSERT(vinput::file::AtomicWriteTextFile(test_file, line + "\n").has_value());
    std::string hotwords;
    std::string error;
    TEST_ASSERT(!LoadTransducerHotwords(test_file.string(), &hotwords, &error));
    TEST_ASSERT(error.find("invalid hotword score; use 'word:3.5' without spaces") !=
                std::string::npos);
  };

  // NaN variations
  check_invalid("word:nan");
  check_invalid("word:NaN");
  check_invalid("word:NAN");
  check_invalid("word:nan(123)");
  check_invalid("word:NaN(payload)");

  // Inf / Infinity variations
  check_invalid("word:inf");
  check_invalid("word:INF");
  check_invalid("word:Inf");
  check_invalid("word:infinity");
  check_invalid("word:Infinity");
  check_invalid("word:INFINITY");

  // Ill-formed numbers starting with digit/sign
  check_invalid("word:1.2.3");
  check_invalid("word:++1");
  check_invalid("word:+-1");
  check_invalid("word:-+1");
  check_invalid("word:--1");
  check_invalid("word:1e9999");

  // Malformed, overflowing, or underflowing hex floats
  check_invalid("word:0x");
  check_invalid("word:0xp+2");
  check_invalid("word:0x1p");
  check_invalid("word:0x1.2.3");
  check_invalid("word:0x1p+9999");
  check_invalid("word:0x1p-10000");
  check_invalid("word:0x1p-151");
  check_invalid("word:0x1p-150");
  check_invalid("word:0x1" + std::string(32, '0') + "." + std::string(269, '0'));
  check_invalid("word:0x1" + std::string(250032, '0') + "p-1000000");
}

void TestUtf8Validation() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  std::string hotwords;
  std::string error;

  // Invalid UTF-8 sequence
  const auto bad_utf8_file = temp_dir->Path() / "bad_utf8.txt";
  {
    std::ofstream out(bad_utf8_file, std::ios::binary);
    const char bad_bytes[] = {'\xff', '\xfe'};
    out.write(bad_bytes, sizeof(bad_bytes));
  }
  TEST_ASSERT(!LoadTransducerHotwords(bad_utf8_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("invalid hotwords file at byte") != std::string::npos);

  // Embedded NUL
  const auto nul_file = temp_dir->Path() / "nul.txt";
  {
    std::ofstream out(nul_file, std::ios::binary);
    const char nul_bytes[] = {'h', 'e', 'l', 'l', 'o', '\0', 'w', 'o', 'r', 'l', 'd', '\n'};
    out.write(nul_bytes, sizeof(nul_bytes));
  }
  TEST_ASSERT(!LoadTransducerHotwords(nul_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("embedded NUL is not allowed") != std::string::npos);

  // Disallowed control character (e.g. 0x07 Bell)
  const auto ctrl_file = temp_dir->Path() / "ctrl.txt";
  {
    std::ofstream out(ctrl_file, std::ios::binary);
    out << "hello\x07world\n";
  }
  TEST_ASSERT(!LoadTransducerHotwords(ctrl_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("control character is not allowed") != std::string::npos);
}

void TestFileSizeLimit() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  // File size exceeding 1 MiB (1024 * 1024 + 16 bytes)
  const auto large_file = temp_dir->Path() / "too_large.txt";
  {
    std::ofstream out(large_file, std::ios::binary);
    const std::string chunk(static_cast<std::size_t>(64) * 1024, 'a');
    for (int i = 0; i < 17; ++i) {
      out << chunk;
    }
  }

  std::string hotwords;
  std::string error;
  TEST_ASSERT(!LoadTransducerHotwords(large_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("exceeds 1 MiB limit") != std::string::npos);

  // Boundary: File size exceeding 1 MiB by exactly 1 byte (1024 * 1024 + 1)
  const auto boundary_file = temp_dir->Path() / "boundary_large.txt";
  {
    std::ofstream out(boundary_file, std::ios::binary);
    const std::string chunk(static_cast<std::size_t>(64) * 1024, 'a');
    for (int i = 0; i < 16; ++i) {
      out << chunk;
    }
    out << 'b';
  }

  error.clear();
  TEST_ASSERT(!LoadTransducerHotwords(boundary_file.string(), &hotwords, &error));
  TEST_ASSERT(error.find("exceeds 1 MiB limit") != std::string::npos);
}

void TestValidateTransducerHotwordAssets() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  ModelInfo info;
  std::string error;

  // Missing modeling_unit
  TEST_ASSERT(!ValidateTransducerHotwordAssets(info, &error));
  TEST_ASSERT(error.find("missing model.modeling_unit") != std::string::npos);

  // Unsupported modeling_unit
  info.model_config["modeling_unit"] = "invalid_unit";
  error.clear();
  TEST_ASSERT(!ValidateTransducerHotwordAssets(info, &error));
  TEST_ASSERT(error.find("unsupported sherpa-onnx hotword modeling_unit") != std::string::npos);

  // Supported cjkchar unit (no bpe_vocab required)
  info.model_config["modeling_unit"] = "cjkchar";
  error.clear();
  TEST_ASSERT(ValidateTransducerHotwordAssets(info, &error));
  TEST_ASSERT(error.empty());

  // BPE unit without bpe_vocab
  info.model_config["modeling_unit"] = "bpe";
  error.clear();
  TEST_ASSERT(!ValidateTransducerHotwordAssets(info, &error));
  TEST_ASSERT(error.find("requires model.bpe_vocab") != std::string::npos);

  // BPE unit with valid bpe_vocab file
  const auto vocab_file = temp_dir->Path() / "bpe.vocab";
  TEST_ASSERT(
      vinput::file::AtomicWriteTextFile(vocab_file, "hello\t-1.0\nworld\t-2.0\n").has_value());
  info.files["bpe_vocab"] = vocab_file.string();
  error.clear();
  TEST_ASSERT(ValidateTransducerHotwordAssets(info, &error));
  TEST_ASSERT(error.empty());
}

void TestBpeHotwordAdaptationAndWarnings() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  // X-ASR-style BPE vocab: single Chinese characters and fullwidth punctuation only appear with
  // leading ▁.
  const auto vocab_file = temp_dir->Path() / "xasr_bpe.vocab";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(vocab_file,
                                                "<unk>\t0\n"
                                                "\xe2\x96\x81\xe4\xbc\x9a\t-4.0\n" // ▁会
                                                "\xe2\x96\x81\xe8\xaf\x9d\t-4.1\n" // ▁话
                                                "\xe2\x96\x81\xe8\xaf\xad\t-4.2\n" // ▁语
                                                "\xe2\x96\x81\xe9\x9f\xb3\t-4.3\n" // ▁音
                                                "\xe2\x96\x81\xe8\xaf\x86\t-4.4\n" // ▁识
                                                "\xe2\x96\x81\xe5\x88\xab\t-4.5\n" // ▁别
                                                "\xe2\x96\x81\xe4\xbb\xa3\t-4.6\n" // ▁代
                                                "\xe2\x96\x81\xe7\xa0\x81\t-4.7\n" // ▁码
                                                "\xe2\x96\x81\xef\xbc\x8c\t-1.0\n" // ▁，
                                                "\xe2\x96\x81\xe3\x80\x81\t-1.0\n" // ▁、
                                                "\xe2\x96\x81:\t-1.0\n"            // ▁:
                                                "\xe2\x96\x81"
                                                "A\t-2.0\n"
                                                "\xe2\x96\x81"
                                                "B\t-2.0\n"
                                                "\xe2\x96\x81"
                                                "Cl\t-3.0\n"
                                                "aude\t-3.1\n"
                                                "a\t-3.2\n"
                                                "b\t-3.2\n"
                                                "c\t-3.2\n")
                  .has_value());

  const auto hw_file = temp_dir->Path() / "bpe_hotwords.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(
                  hw_file,
                  "\xe4\xbc\x9a\xe8\xaf\x9d:3\n"                 // 会话:3 -> 会 话 :3
                  "\xe4\xbc\x9a \xe8\xaf\x9d:2.5\n"              // 会 话:2.5 -> 会 话 :2.5
                  "Claude\xe4\xbb\xa3\xe7\xa0\x81:4\n"           // Claude代码:4 -> Claude 代 码 :4
                  "Claude\xef\xbc\x8c\xe4\xbc\x9a\xe8\xaf\x9d\n" // Claude，会话 -> Claude ， 会 话
                  "A\xe3\x80\x81"
                  "B\n"                                                // A、B -> A 、 B
                  "\xe8\xaf\xad\xe9\x9f\xb3\xe8\xaf\x86\xe5\x88\xab\n" // 语音识别 -> 语 音 识 别
                  "\xe2\x96\x81\xe4\xbc\x9a \xe2\x96\x81\xe8\xaf\x9d:5\n") // ▁会 ▁话:5 preserved
                  .has_value());

  ModelInfo bpe_info;
  bpe_info.model_config["modeling_unit"] = "bpe";
  bpe_info.files["bpe_vocab"] = vocab_file.string();

  auto adapted_res = LoadTransducerHotwordsForModel(bpe_info, hw_file.string());
  TEST_ASSERT(adapted_res.has_value());
  TEST_ASSERT(adapted_res->warnings.empty());
  TEST_ASSERT(adapted_res->hotwords == "\xe4\xbc\x9a \xe8\xaf\x9d :3\n"
                                       "\xe4\xbc\x9a \xe8\xaf\x9d :2.5\n"
                                       "Claude \xe4\xbb\xa3 \xe7\xa0\x81 :4\n"
                                       "Claude \xef\xbc\x8c \xe4\xbc\x9a \xe8\xaf\x9d\n"
                                       "A \xe3\x80\x81 B\n"
                                       "\xe8\xaf\xad \xe9\x9f\xb3 \xe8\xaf\x86 \xe5\x88\xab\n"
                                       "\xe2\x96\x81\xe4\xbc\x9a \xe2\x96\x81\xe8\xaf\x9d :5\n");

  // Literal colon after a splittable char must NOT produce a ':'-prefixed token
  const auto colon_hw = temp_dir->Path() / "colon_bpe.txt";
  TEST_ASSERT(
      vinput::file::AtomicWriteTextFile(colon_hw, "\xe4\xbc\x9a:abc\n").has_value()); // 会:abc
  auto colon_res = LoadTransducerHotwordsForModel(bpe_info, colon_hw.string());
  TEST_ASSERT(colon_res.has_value());
  TEST_ASSERT(colon_res->hotwords.empty());
  TEST_ASSERT(colon_res->issues.size() == 1);
  TEST_ASSERT(colon_res->warnings.size() == 1);

  // Pretokenized line with missing piece emits warning while preserving text
  const auto bad_pretok_hw = temp_dir->Path() / "bad_pretok.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(
                  bad_pretok_hw, "\xe2\x96\x81\xe4\xbc\x9a \xe2\x96\x81\xe9\xbe\x98:3\n")
                  .has_value()); // ▁会 ▁龘:3
  auto bad_pretok_res = LoadTransducerHotwordsForModel(bpe_info, bad_pretok_hw.string());
  TEST_ASSERT(bad_pretok_res.has_value());
  TEST_ASSERT(bad_pretok_res->hotwords.empty());
  TEST_ASSERT(bad_pretok_res->issues.size() == 1);
  TEST_ASSERT(bad_pretok_res->warnings.size() == 1);
  TEST_ASSERT(bad_pretok_res->warnings[0].find("\xe2\x96\x81\xe9\xbe\x98") != std::string::npos);

  // Unmatched token emits a non-fatal warning
  const auto oov_file = temp_dir->Path() / "oov_hotwords.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(
                  oov_file, "\xe4\xbc\x9a\xe8\xaf\x9d\xe9\xbe\x98:3\n") // 会话龘:3
                  .has_value());
  auto oov_res = LoadTransducerHotwordsForModel(bpe_info, oov_file.string());
  TEST_ASSERT(oov_res.has_value());
  TEST_ASSERT(oov_res->hotwords.empty());
  TEST_ASSERT(oov_res->issues.size() == 1);
  TEST_ASSERT(oov_res->warnings.size() == 1);
  TEST_ASSERT(oov_res->warnings[0].find("\xe9\xbe\x98") != std::string::npos);

  // NotifyLocalAsrWarnings emits a single daemon-native warning for 1 warning,
  // and collapses multiple warnings into one summary popup so desktop notifications stay
  // restrained.
  std::vector<vinput::notify::Notification> delivered;
  auto sink = [&delivered](const vinput::notify::Notification& n) { delivered.push_back(n); };
  NotifyLocalAsrWarnings(oov_res->warnings, sink);
  TEST_ASSERT(delivered.size() == 1);
  TEST_ASSERT(delivered[0].level == vinput::notify::NotificationLevel::Warning);
  TEST_ASSERT(delivered[0].body.find("\xe9\xbe\x98") != std::string::npos);

  delivered.clear();
  const std::vector<std::string> multi_warnings = {"warning one", "warning two", "warning three"};
  NotifyLocalAsrWarnings(multi_warnings, sink);
  TEST_ASSERT(delivered.size() == 1);
  TEST_ASSERT(delivered[0].level == vinput::notify::NotificationLevel::Warning);
  TEST_ASSERT(delivered[0].body == "warning one\nwarning two\nwarning three");

  // Vocab with multi-char Chinese merge leaves connected word intact
  const auto merged_vocab = temp_dir->Path() / "merged_bpe.vocab";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(
                  merged_vocab, "<unk>\t0\n\xe2\x96\x81\xe4\xbc\x9a\xe8\xaf\x9d\t-3.0\n")
                  .has_value());
  const auto simple_hw = temp_dir->Path() / "simple_bpe.txt";
  TEST_ASSERT(
      vinput::file::AtomicWriteTextFile(simple_hw, "\xe4\xbc\x9a\xe8\xaf\x9d:3\n").has_value());
  ModelInfo merged_info;
  merged_info.model_config["modeling_unit"] = "bpe";
  merged_info.files["bpe_vocab"] = merged_vocab.string();
  auto merged_res = LoadTransducerHotwordsForModel(merged_info, simple_hw.string());
  TEST_ASSERT(merged_res.has_value());
  TEST_ASSERT(merged_res->warnings.empty());
  TEST_ASSERT(merged_res->hotwords == "\xe4\xbc\x9a\xe8\xaf\x9d :3\n");

  // cjkchar checks tokens without applying BPE adaptation.
  const auto cjk_tokens = temp_dir->Path() / "cjk_tokens.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(cjk_tokens, "会 1\n话 2\n").has_value());
  ModelInfo cjkchar_info;
  cjkchar_info.model_config["modeling_unit"] = "cjkchar";
  cjkchar_info.files["tokens"] = cjk_tokens.string();
  auto non_bpe_res = LoadTransducerHotwordsForModel(cjkchar_info, simple_hw.string());
  TEST_ASSERT(non_bpe_res.has_value());
  TEST_ASSERT(non_bpe_res->warnings.empty());
  TEST_ASSERT(non_bpe_res->hotwords == "\xe4\xbc\x9a\xe8\xaf\x9d :3\n");

  // bpe modeling unit without bpe_vocab fails when hotwords exist
  ModelInfo missing_vocab_info;
  missing_vocab_info.model_config["modeling_unit"] = "bpe";
  auto missing_vocab_res = LoadTransducerHotwordsForModel(missing_vocab_info, simple_hw.string());
  TEST_ASSERT(!missing_vocab_res.has_value());
  TEST_ASSERT(missing_vocab_res.error().find("requires model.bpe_vocab") != std::string::npos);
}

void TestBpeHotwordShorterTiePreservesValidWord() {
  using namespace vinput::daemon::asr;

  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);

  // "会话音" is fully encodable via ▁会 (-1) + 话音 (-2) = -3, which ties with ▁会话 (-3) + 0.
  // AdaptBpeWord must preserve "会话音" intact rather than splitting it into "会 话音" (<unk>).
  const auto tie_vocab = temp_dir->Path() / "tie_bpe.vocab";
  TEST_ASSERT(
      vinput::file::AtomicWriteTextFile(tie_vocab,
                                        "<unk>\t0\n"
                                        "\xe2\x96\x81\xe4\xbc\x9a\t-1.0\n"             // ▁会
                                        "\xe8\xaf\x9d\xe9\x9f\xb3\t-2.0\n"             // 话音
                                        "\xe2\x96\x81\xe4\xbc\x9a\xe8\xaf\x9d\t-3.0\n" // ▁会话
                                        )
          .has_value());
  const auto tie_hw = temp_dir->Path() / "tie_hw.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(tie_hw, "\xe4\xbc\x9a\xe8\xaf\x9d\xe9\x9f\xb3:3\n")
                  .has_value());

  ModelInfo info;
  info.model_config["modeling_unit"] = "bpe";
  info.files["bpe_vocab"] = tie_vocab.string();

  auto res = LoadTransducerHotwordsForModel(info, tie_hw.string());
  TEST_ASSERT(res.has_value());
  TEST_ASSERT(res->warnings.empty());
  TEST_ASSERT(res->hotwords == "\xe4\xbc\x9a\xe8\xaf\x9d\xe9\x9f\xb3 :3\n");
}

void TestHotwordValidationByLine() {
  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);
  const auto vocab = temp_dir->Path() / "validation.vocab";
  TEST_ASSERT(
      vinput::file::AtomicWriteTextFile(
          vocab, "<unk>\t0\n\xe2\x96\x81\xe8\xaf\xad\t-4.2\n\xe2\x96\x81\xe9\x9f\xb3\t-4.3\n")
          .has_value());

  ModelInfo info;
  info.family = "transducer";
  info.supports_hotwords = true;
  info.model_config["modeling_unit"] = "bpe";
  info.files["bpe_vocab"] = vocab.string();

  const std::string mixed = "\xe2\x96\x81\xe8\xaf\xad \xe2\x96\x81\xe9\x9f\xb3\n\n"
                            "\xe2\x96\x81\xe8\xaf\xad <unk>\n";
  auto valid_result = ValidateHotwordContent(info, mixed);
  TEST_ASSERT(valid_result.has_value());
  TEST_ASSERT(valid_result->entry_count == 2);
  TEST_ASSERT(valid_result->issues.size() == 1);
  TEST_ASSERT(valid_result->issues[0].line == 3);
  TEST_ASSERT(valid_result->issues[0].text == "\xe2\x96\x81\xe8\xaf\xad <unk>");

  const auto delta = temp_dir->Path() / "valid.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(
                  delta, "\xe2\x96\x81\xe8\xaf\xad \xe2\x96\x81\xe9\x9f\xb3\n")
                  .has_value());
  auto file_result = ValidateHotwordFile(info, delta.string());
  TEST_ASSERT(file_result.has_value());
  TEST_ASSERT(file_result->entry_count == 1);
  TEST_ASSERT(file_result->issues.empty());

  auto malformed = ValidateHotwordContent(info, "word :3\n");
  TEST_ASSERT(!malformed.has_value());
  TEST_ASSERT(malformed.error().find("line 1") != std::string::npos);

  info.supports_hotwords = false;
  auto unsupported = ValidateHotwordContent(info, mixed);
  TEST_ASSERT(unsupported.has_value());
  TEST_ASSERT(unsupported->issues.size() == 1);
  TEST_ASSERT(unsupported->issues[0].line == 0);

  info.family = "qwen3_asr";
  info.supports_hotwords = true;
  auto prompt = ValidateHotwordContent(info, mixed);
  TEST_ASSERT(prompt.has_value());
  TEST_ASSERT(prompt->issues.empty());

  std::string with_nul = "word";
  with_nul.push_back('\0');
  auto invalid_content = ValidateHotwordContent(info, with_nul);
  TEST_ASSERT(!invalid_content.has_value());
  TEST_ASSERT(invalid_content.error().find("embedded NUL") != std::string::npos);

  info.family = "transducer";
  info.files.clear();
  auto missing = ValidateHotwordContent(info, mixed);
  TEST_ASSERT(missing.has_value());
  TEST_ASSERT(missing->issues.size() == 1);
  TEST_ASSERT(missing->issues[0].line == 0);
  TEST_ASSERT(missing->issues[0].reason.find("requires model.bpe_vocab") != std::string::npos);
}

void TestCjkcharHotwordValidation() {
  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);
  const auto tokens = temp_dir->Path() / "tokens.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(
                  tokens, "<blk> 0\n会 1\n话 2\nhello 3\nworld 4\n- 5\nöffnen 6\n"
                          "l'été 7\n， 8\n▁known 9\npiece 10\n11\n")
                  .has_value());
  ModelInfo info;
  info.family = "transducer";
  info.supports_hotwords = true;
  info.model_config["modeling_unit"] = "cjkchar";
  info.files["tokens"] = tokens.string();
  const std::string valid = "会话:3\n会\t话\nhello-world\nöffnen\nl'été\nhello，会话\n"
                            "▁known piece:2\n";
  auto checked = ValidateHotwordContent(info, valid);
  TEST_ASSERT(checked.has_value());
  TEST_ASSERT(checked->issues.empty());
  const auto hotwords = temp_dir->Path() / "shared.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(hotwords, valid).has_value());
  auto loaded = LoadTransducerHotwordsForModel(info, hotwords.string());
  TEST_ASSERT(loaded.has_value());
  TEST_ASSERT(loaded->warnings.empty());
  TEST_ASSERT(loaded->hotwords == "会话 :3\n会\t话\nhello-world\nöffnen\nl'été\n"
                                  "hello，会话\n▁known piece :2\n");

  const std::string mixed = "会话:3\n\n龘:2\nhello龘\n▁known missing\n";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(hotwords, mixed).has_value());
  auto invalid = ValidateHotwordFile(info, hotwords.string());
  TEST_ASSERT(invalid.has_value());
  TEST_ASSERT(invalid->entry_count == 4);
  TEST_ASSERT(invalid->issues.size() == 3);
  TEST_ASSERT(invalid->issues[0].line == 3);
  TEST_ASSERT(invalid->issues[0].text == "龘");
  TEST_ASSERT(invalid->issues[0].reason.find("cannot be encoded") != std::string::npos);
  TEST_ASSERT(invalid->issues[1].text == "hello龘");
  TEST_ASSERT(invalid->issues[2].text == "▁known missing");
  loaded = LoadTransducerHotwordsForModel(info, hotwords.string());
  TEST_ASSERT(loaded.has_value());
  TEST_ASSERT(loaded->hotwords.empty());
  TEST_ASSERT(loaded->warnings.size() == 3);
  TEST_ASSERT(loaded->warnings[0].find("龘") != std::string::npos);
  const auto unchanged = vinput::file::ReadTextFile(hotwords);
  TEST_ASSERT(unchanged.has_value() && *unchanged == mixed);

  // Upstream merges Latin letters: a character-only vocabulary cannot encode "hello".
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(tokens, "h 0\ne 1\nl 2\no 3\n").has_value());
  checked = ValidateHotwordContent(info, "hello\n");
  TEST_ASSERT(checked.has_value());
  TEST_ASSERT(checked->issues.size() == 1);
  TEST_ASSERT(checked->issues[0].line == 1);
  TEST_ASSERT(checked->issues[0].text == "hello");

  for (const auto* content : {"", "会 not-an-id\n", "会 0 extra\n"}) {
    TEST_ASSERT(vinput::file::AtomicWriteTextFile(tokens, content).has_value());
    checked = ValidateHotwordContent(info, "会\n");
    TEST_ASSERT(checked.has_value());
    TEST_ASSERT(checked->issues.size() == 1);
    TEST_ASSERT(checked->issues[0].line == 0);
    TEST_ASSERT(checked->issues[0].reason.find("cannot validate") != std::string::npos);
  }
  info.files.clear();
  checked = ValidateHotwordContent(info, "会\n");
  TEST_ASSERT(checked.has_value());
  TEST_ASSERT(checked->issues[0].reason.find("missing model.tokens") != std::string::npos);
}

void TestHotwordAssetFilesystemErrors() {
  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);
  const auto vocab = temp_dir->Path() / "loop.vocab";
  std::filesystem::create_symlink(vocab.filename(), vocab);
  const auto hotwords = temp_dir->Path() / "shared.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(hotwords, "hello\n").has_value());
  ModelInfo info;
  info.family = "transducer";
  info.supports_hotwords = true;
  info.files["bpe_vocab"] = vocab.string();
  for (const auto* unit : {"bpe", "bbpe", "cjkchar+bpe"}) {
    info.model_config["modeling_unit"] = unit;
    const auto checked = ValidateHotwordContent(info, "hello\n");
    TEST_ASSERT(checked.has_value());
    TEST_ASSERT(checked->issues.size() == 1);
    TEST_ASSERT(checked->issues[0].line == 0);
    const auto loaded = LoadTransducerHotwordsForModel(info, hotwords.string());
    TEST_ASSERT(!loaded.has_value());
    std::string error;
    TEST_ASSERT(!ValidateTransducerHotwordAssets(info, &error));
    TEST_ASSERT(!error.empty());
  }
  info.model_config["modeling_unit"] = "cjkchar";
  info.files["tokens"] = vocab.string();
  const auto checked = ValidateHotwordContent(info, "hello\n");
  TEST_ASSERT(checked.has_value());
  TEST_ASSERT(checked->issues[0].reason.find("cannot validate") != std::string::npos);
}

void TestUnvalidatedHotwordUnits() {
  auto temp_dir = vinput::file::ScopedTempDir::Create();
  TEST_ASSERT(temp_dir != nullptr);
  const auto vocab = temp_dir->Path() / "bpe.vocab";
  const auto hotwords = temp_dir->Path() / "shared.txt";
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(vocab, "<unk>\t0\n▁hello\t-1\n").has_value());
  TEST_ASSERT(vinput::file::AtomicWriteTextFile(hotwords, "hello\n").has_value());
  ModelInfo info;
  info.family = "transducer";
  info.supports_hotwords = true;
  info.files["bpe_vocab"] = vocab.string();
  for (const auto* unit : {"bbpe", "cjkchar+bpe"}) {
    info.model_config["modeling_unit"] = unit;
    const auto checked = ValidateHotwordContent(info, "hello\n");
    TEST_ASSERT(checked.has_value());
    TEST_ASSERT(checked->issues.size() == 1);
    TEST_ASSERT(checked->issues[0].line == 0);
    TEST_ASSERT(checked->issues[0].reason.find("cannot validate") != std::string::npos);
    TEST_ASSERT(checked->issues[0].reason.find("unsupported") == std::string::npos);
    // GUI/CLI explain that entry encoding was not checked; runtime keeps the
    // previously accepted asset-check and serialization behavior.
    const auto loaded = LoadTransducerHotwordsForModel(info, hotwords.string());
    TEST_ASSERT(loaded.has_value());
    TEST_ASSERT(loaded->issues.empty());
    TEST_ASSERT(loaded->warnings.empty());
    TEST_ASSERT(loaded->hotwords == "hello\n");
  }
}

} // namespace

int main() {
  TestFamilyCheckers();
  TestEmptyAndNonexistentFiles();
  TestValidHotwordsParsing();
  TestColonHandling();
  TestInvalidScores();
  TestUtf8Validation();
  TestFileSizeLimit();
  TestValidateTransducerHotwordAssets();
  TestBpeHotwordAdaptationAndWarnings();
  TestBpeHotwordShorterTiePreservesValidWord();
  TestHotwordValidationByLine();
  TestCjkcharHotwordValidation();
  TestHotwordAssetFilesystemErrors();
  TestUnvalidatedHotwordUnits();

  std::printf("All test_hotword_utils tests passed!\n");
  return 0;
}
