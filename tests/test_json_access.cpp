#include <cstdint>
#include <cstdlib>
#include <glaze/json/json_t.hpp>
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <iostream>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "common/config/core_config.h"
#include "common/config/core_config_types.h"
#include "common/json/json_access.h"

namespace {

void Expect(bool condition, const char* message, const char* file, int line) {
  if (!condition) {
    std::cerr << "Assertion failed: " << message << " at " << file << ":" << line << '\n';
    std::abort();
  }
}

#define TEST_EXPECT(cond) Expect((cond), #cond, __FILE__, __LINE__)

std::string ToJson(const glz::json_t& value) {
  std::string out;
  TEST_EXPECT(!bool(glz::write_json(value, out)));
  return out;
}

// `FromStrings` must produce `["a","b"]`, never the double-wrapped `[["a","b"]]`
// that an initializer-list return `{std::move(array)}` would produce.
void TestFromStringsIsFlat() {
  const auto value = vinput::json::FromStrings(std::vector<std::string>{"a", "b"});
  TEST_EXPECT(value.is_array());
  TEST_EXPECT(ToJson(value) == R"(["a","b"])");
  const auto round_tripped = vinput::json::Strings(value);
  TEST_EXPECT(round_tripped == std::vector<std::string>({"a", "b"}));

  const auto empty_array = vinput::json::FromStrings(std::vector<std::string>{});
  TEST_EXPECT(empty_array.is_array());
  TEST_EXPECT(empty_array.empty());
  TEST_EXPECT(ToJson(empty_array) == R"([])");
}

// `FromStringMap` must produce `{"k":"v"}`, never the double-wrapped `[{"k":"v"}]`.
void TestFromStringMapIsFlat() {
  const auto value = vinput::json::FromStringMap(std::map<std::string, std::string>{{"k", "v"}});
  TEST_EXPECT(value.is_object());
  TEST_EXPECT(ToJson(value) == R"({"k":"v"})");
  const auto round_tripped = vinput::json::StringMap(value);
  TEST_EXPECT(round_tripped.size() == 1);
  TEST_EXPECT(round_tripped.at("k") == "v");

  const auto empty_object = vinput::json::FromStringMap({});
  TEST_EXPECT(empty_object.is_object());
  TEST_EXPECT(empty_object.empty());
  TEST_EXPECT(ToJson(empty_object) == R"({})");
}

// `EmptyObject` must produce a valid empty JSON object, not an array.
void TestEmptyObjectIsObject() {
  const auto& empty = vinput::json::EmptyObject();
  TEST_EXPECT(empty.is_object());
  TEST_EXPECT(empty.empty());
  TEST_EXPECT(ToJson(empty) == R"({})");
}

// Guards the user-facing regression in #519: saving and reloading core config
// used to strip `registry.base_urls` and command provider `args` / `env`
// because they were serialized double-wrapped and silently dropped on parse.
void TestCoreConfigRoundTrip() {
  constexpr std::string_view kConfigText = R"({
    "registry": {"base_urls": ["https://registry.example.com/main"]},
    "asr": {
      "active_provider": "example-batch",
      "providers": [
        {
          "id": "example-batch",
          "type": "command",
          "command": "python3",
          "args": ["/path/to/provider", "--flag"],
          "env": {"EXAMPLE_API_KEY": "secret", "EXAMPLE_URL": "http://127.0.0.1:9999/v1"}
        }
      ]
    }
  })";

  CoreConfig config;
  std::string error;
  TEST_EXPECT(CoreConfigFromJson(kConfigText, &config, &error));
  TEST_EXPECT(config.registry.baseUrls.size() == 1);
  TEST_EXPECT(config.asr.providers.size() == 1);

  const auto* provider = std::get_if<CommandAsrProvider>(&config.asr.providers.front());
  TEST_EXPECT(provider != nullptr);
  TEST_EXPECT(provider->args.size() == 2);
  TEST_EXPECT(provider->env.size() == 2);

  const std::string serialized = CoreConfigToJson(config);
  // Ensure flat serialization without double arrays
  TEST_EXPECT(serialized.find(R"("base_urls": [)") != std::string::npos);
  TEST_EXPECT(serialized.find(R"([["https://registry.example.com/main"]])") == std::string::npos);
  TEST_EXPECT(serialized.find(R"("/path/to/provider")") != std::string::npos);
  TEST_EXPECT(serialized.find(R"("EXAMPLE_API_KEY": "secret")") != std::string::npos);

  CoreConfig reloaded;
  TEST_EXPECT(CoreConfigFromJson(serialized, &reloaded, &error));
  TEST_EXPECT(reloaded.registry.baseUrls.size() == 1);
  TEST_EXPECT(reloaded.registry.baseUrls.front() == "https://registry.example.com/main");

  const auto* reloaded_provider = std::get_if<CommandAsrProvider>(&reloaded.asr.providers.front());
  TEST_EXPECT(reloaded_provider != nullptr);
  TEST_EXPECT(reloaded_provider->args.size() == 2);
  TEST_EXPECT(reloaded_provider->args.at(0) == "/path/to/provider");
  TEST_EXPECT(reloaded_provider->args.at(1) == "--flag");
  TEST_EXPECT(reloaded_provider->env.size() == 2);
  TEST_EXPECT(reloaded_provider->env.at("EXAMPLE_API_KEY") == "secret");
  TEST_EXPECT(reloaded_provider->env.at("EXAMPLE_URL") == "http://127.0.0.1:9999/v1");
}

void TestLlmProviderJsonObjectRoundTrip() {
  constexpr std::string_view kConfigText = R"({
    "llm": {
      "providers": [
        {
          "id": "provider-default",
          "base_url": "https://api.openai.com/v1"
        },
        {
          "id": "provider-no-json",
          "base_url": "http://127.0.0.1:11434/v1",
          "json_object": false
        }
      ]
    }
  })";

  CoreConfig config;
  std::string error;
  TEST_EXPECT(CoreConfigFromJson(kConfigText, &config, &error));
  TEST_EXPECT(config.llm.providers.size() == 2);
  TEST_EXPECT(config.llm.providers[0].id == "provider-default");
  TEST_EXPECT(config.llm.providers[0].json_object == true);
  TEST_EXPECT(config.llm.providers[1].id == "provider-no-json");
  TEST_EXPECT(config.llm.providers[1].json_object == false);

  const std::string serialized = CoreConfigToJson(config);
  // Default json_object == true is omitted to keep config clean
  TEST_EXPECT(serialized.find(R"("json_object": false)") != std::string::npos);
  TEST_EXPECT(serialized.find(R"("json_object": true)") == std::string::npos);

  CoreConfig reloaded;
  TEST_EXPECT(CoreConfigFromJson(serialized, &reloaded, &error));
  TEST_EXPECT(reloaded.llm.providers.size() == 2);
  TEST_EXPECT(reloaded.llm.providers[0].json_object == true);
  TEST_EXPECT(reloaded.llm.providers[1].json_object == false);
}

void TestInt64Bounds() {
  const auto value = [](double number) {
    return glz::json_t(glz::json_t::object_t{{"n", glz::json_t(number)}});
  };
  TEST_EXPECT(vinput::json::Int64(value(0x1p63), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int64(value(0x1p64), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int64(value(12.5), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int64(value(static_cast<double>(std::numeric_limits<int64_t>::min())),
                                  "n", -7) == std::numeric_limits<int64_t>::min());
  TEST_EXPECT(vinput::json::Int64(value(1700000000.0), "n", -7) == 1700000000);

  glz::json_t parsed;
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 9223372036854775808})")));
  TEST_EXPECT(vinput::json::Int64(parsed, "n", -7) == -7);
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": -9223372036854775808})")));
  TEST_EXPECT(vinput::json::Int64(parsed, "n", -7) == std::numeric_limits<int64_t>::min());
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 9223372036854774784})")));
  TEST_EXPECT(vinput::json::Int64(parsed, "n", -7) == 9223372036854774784LL);

  // Glaze stores JSON numbers as double, so extreme integer literals round
  // before the range check: INT64_MAX rounds up to the exclusive 2^63 bound,
  // while INT64_MIN - 1 rounds to exactly -2^63 and is accepted.
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 9223372036854775807})")));
  TEST_EXPECT(vinput::json::Int64(parsed, "n", -7) == -7);
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": -9223372036854775809})")));
  TEST_EXPECT(vinput::json::Int64(parsed, "n", -7) == std::numeric_limits<int64_t>::min());
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": -1e19})")));
  TEST_EXPECT(vinput::json::Int64(parsed, "n", -7) == -7);

  TEST_EXPECT(vinput::json::Int64(value(std::numeric_limits<double>::quiet_NaN()), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int64(value(std::numeric_limits<double>::infinity()), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int64(value(-std::numeric_limits<double>::infinity()), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int64(glz::json_t(glz::json_t::object_t{{"n", glz::json_t("7")}}), "n",
                                  -7) == -7);
  TEST_EXPECT(vinput::json::Int64(glz::json_t(glz::json_t::object_t{}), "n", -7) == -7);
}

void TestIntBounds() {
  const auto value = [](double number) {
    return glz::json_t(glz::json_t::object_t{{"n", glz::json_t(number)}});
  };
  const auto int_min = static_cast<double>(std::numeric_limits<int>::min());
  const auto int_max = static_cast<double>(std::numeric_limits<int>::max());
  TEST_EXPECT(vinput::json::Int(value(int_min), "n", -7) == std::numeric_limits<int>::min());
  TEST_EXPECT(vinput::json::Int(value(int_max), "n", -7) == std::numeric_limits<int>::max());
  TEST_EXPECT(vinput::json::Int(value(int_max + 1.0), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(int_min - 1.0), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(4294967296.0), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(4294967297.0), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(0x1p63), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(12.5), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(std::numeric_limits<double>::quiet_NaN()), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(std::numeric_limits<double>::infinity()), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(value(-std::numeric_limits<double>::infinity()), "n", -7) == -7);
  TEST_EXPECT(vinput::json::Int(glz::json_t(glz::json_t::object_t{{"n", glz::json_t("1")}}), "n",
                                -7) == -7);
  TEST_EXPECT(vinput::json::Int(glz::json_t(glz::json_t::object_t{}), "n", -7) == -7);

  glz::json_t parsed;
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 2147483647})")));
  TEST_EXPECT(vinput::json::Int(parsed, "n", -7) == std::numeric_limits<int>::max());
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": -2147483648})")));
  TEST_EXPECT(vinput::json::Int(parsed, "n", -7) == std::numeric_limits<int>::min());
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 2147483648})")));
  TEST_EXPECT(vinput::json::Int(parsed, "n", -7) == -7);
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": -2147483649})")));
  TEST_EXPECT(vinput::json::Int(parsed, "n", -7) == -7);
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 4294967297})")));
  TEST_EXPECT(vinput::json::Int(parsed, "n", -7) == -7);
}

void TestUInt64Bounds() {
  const auto value = [](double number) {
    return glz::json_t(glz::json_t::object_t{{"n", glz::json_t(number)}});
  };
  TEST_EXPECT(vinput::json::UInt64(value(0.0), "n", 7) == 0);
  TEST_EXPECT(vinput::json::UInt64(value(-0.0), "n", 7) == 0);
  TEST_EXPECT(vinput::json::UInt64(value(1700000000.0), "n", 7) == 1700000000);
  TEST_EXPECT(vinput::json::UInt64(value(0x1p62), "n", 7) == (1ULL << 62));
  TEST_EXPECT(vinput::json::UInt64(value(9223372036854774784.0), "n", 7) == 9223372036854774784ULL);
  TEST_EXPECT(vinput::json::UInt64(value(-1.0), "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(value(-0.5), "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(value(static_cast<double>(std::numeric_limits<int64_t>::min())),
                                   "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(value(12.5), "n", 7) == 7);
  // The exclusive 2^63 bound matches Int64 and must not widen to uint64.
  TEST_EXPECT(vinput::json::UInt64(value(0x1p63), "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(value(0x1p64), "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(value(std::numeric_limits<double>::quiet_NaN()), "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(value(std::numeric_limits<double>::infinity()), "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(value(-std::numeric_limits<double>::infinity()), "n", 7) == 7);
  TEST_EXPECT(vinput::json::UInt64(glz::json_t(glz::json_t::object_t{{"n", glz::json_t("1")}}), "n",
                                   7) == 7);
  TEST_EXPECT(vinput::json::UInt64(glz::json_t(glz::json_t::object_t{}), "n", 7) == 7);

  glz::json_t parsed;
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": -1})")));
  TEST_EXPECT(vinput::json::UInt64(parsed, "n", 7) == 7);
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 9223372036854775808})")));
  TEST_EXPECT(vinput::json::UInt64(parsed, "n", 7) == 7);
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 18446744073709551616})")));
  TEST_EXPECT(vinput::json::UInt64(parsed, "n", 7) == 7);
  TEST_EXPECT(!bool(glz::read_json(parsed, R"({"n": 9223372036854774784})")));
  TEST_EXPECT(vinput::json::UInt64(parsed, "n", 7) == 9223372036854774784ULL);
}

void TestIsSingleJsonValue() {
  using vinput::json::IsSingleJsonValue;

  // Empty or whitespace-only
  TEST_EXPECT(!IsSingleJsonValue(""));
  TEST_EXPECT(!IsSingleJsonValue("   "));
  TEST_EXPECT(!IsSingleJsonValue("\n\t  \r"));

  // Scalars
  TEST_EXPECT(IsSingleJsonValue("123"));
  TEST_EXPECT(IsSingleJsonValue("-45.67"));
  TEST_EXPECT(IsSingleJsonValue("true"));
  TEST_EXPECT(IsSingleJsonValue("false"));
  TEST_EXPECT(IsSingleJsonValue("null"));
  TEST_EXPECT(IsSingleJsonValue("  \"hello world\"  "));
  TEST_EXPECT(IsSingleJsonValue(R"("hello \"world\"")"));
  TEST_EXPECT(IsSingleJsonValue(R"("")"));

  // Invalid or multiple scalars
  TEST_EXPECT(!IsSingleJsonValue(R"("unclosed)"));
  TEST_EXPECT(!IsSingleJsonValue(R"("escaped quote \")"));
  TEST_EXPECT(!IsSingleJsonValue("123 456"));
  TEST_EXPECT(!IsSingleJsonValue("true false"));
  TEST_EXPECT(!IsSingleJsonValue("\"foo\" \"bar\""));

  // Objects and arrays
  TEST_EXPECT(IsSingleJsonValue("{}"));
  TEST_EXPECT(IsSingleJsonValue("[]"));
  TEST_EXPECT(IsSingleJsonValue(R"({"a": 1, "b": [true, false, "str"]})"));
  TEST_EXPECT(IsSingleJsonValue(R"([1, {"nested": "value"} , [3, 4]])"));
  TEST_EXPECT(IsSingleJsonValue(R"({"key with } brace": "value with \" and { bracket"})"));

  // Multiple or malformed compound values
  TEST_EXPECT(!IsSingleJsonValue(R"({"a": 1} junk)"));
  TEST_EXPECT(!IsSingleJsonValue(R"({"a": 1} {"b": 2})"));
  TEST_EXPECT(!IsSingleJsonValue(R"([1, 2] [3, 4])"));
  TEST_EXPECT(!IsSingleJsonValue(R"({"a": 1)"));
  TEST_EXPECT(!IsSingleJsonValue(R"([1, 2)"));
  TEST_EXPECT(!IsSingleJsonValue(R"({"a": "unclosed string})"));
}

} // namespace

int main() {
  TestFromStringsIsFlat();
  TestFromStringMapIsFlat();
  TestEmptyObjectIsObject();
  TestCoreConfigRoundTrip();
  TestLlmProviderJsonObjectRoundTrip();
  TestInt64Bounds();
  TestIntBounds();
  TestUInt64Bounds();
  TestIsSingleJsonValue();
  std::cout << "test_json_access: all assertions passed\n";
  return 0;
}
