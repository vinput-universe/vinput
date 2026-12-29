#include <cstdlib>
#include <iostream>
#include <string>

#include "common/asr/recognition_result.h"
#include "common/client/client_event.h"

namespace {

void ExpectEq(const std::string& actual, const std::string& expected, const std::string& msg = "") {
  if (actual != expected) {
    std::cerr << "ExpectEq failed: expected '" << expected << "', got '" << actual << "' (" << msg
              << ")\n";
    std::abort();
  }
}

void TestSerializeStatusEvent() {
  const std::string json = vinput::client::SerializeStatusEvent("recording", true);
  ExpectEq(json, R"({"type":"status","status":"recording","ime":true})", "Status true mismatch");

  const std::string json_silent = vinput::client::SerializeStatusEvent("idle", false);
  ExpectEq(json_silent, R"({"type":"status","status":"idle","ime":false})",
           "Status false mismatch");
}

void TestSerializePartialEvent() {
  const std::string json = vinput::client::SerializePartialEvent("testing audio", true);
  ExpectEq(json, R"({"type":"partial","text":"testing audio","ime":true})",
           "Partial true mismatch");

  const std::string json_silent = vinput::client::SerializePartialEvent("bg audio", false);
  ExpectEq(json_silent, R"({"type":"partial","text":"bg audio","ime":false})",
           "Partial false mismatch");
}

void TestSerializeCommittedEvent() {
  vinput::result::Payload payload;
  payload.commitText = "Hello world.";
  payload.candidates = {
      {.text = "Hello world.", .source = "llm"},
      {.text = "Hello world", .source = "raw"},
  };

  const std::string json = vinput::client::SerializeCommittedEvent(payload, true);
  ExpectEq(
      json,
      R"({"type":"committed","text":"Hello world.","candidates":[{"text":"Hello world.","source":"llm"},{"text":"Hello world","source":"raw"}],"ime":true})",
      "Committed true mismatch");

  const auto timed = vinput::client::SerializeCommittedEvent(
      payload, true,
      vinput::client::AudioTimeRange{.start_ms = 1700000000000, .end_ms = 1700000001250});
  ExpectEq(timed, json.substr(0, json.size() - 1) +
                      R"(,"start_ms":1700000000000,"end_ms":1700000001250})");

  const std::string json_silent = vinput::client::SerializeCommittedEvent(payload, false);
  ExpectEq(
      json_silent,
      R"({"type":"committed","text":"Hello world.","candidates":[{"text":"Hello world.","source":"llm"},{"text":"Hello world","source":"raw"}],"ime":false})",
      "Committed false mismatch");
}

void TestRawTokens() {
  const vinput::client::AudioTimeRange audio{.start_ms = 1000, .end_ms = 1500};
  vinput::result::Payload payload;
  payload.commitText = "周一";
  payload.candidates = {
      {.text = "周一", .source = "llm", .tokens = {{"周一", 0}}},
      {.text = "Monday",
       .source = "raw",
       .tokens = {{"M", 0}, {"on", 80}, {"da", 320}, {"y", 500}}},
  };
  ExpectEq(
      vinput::client::SerializeCommittedEvent(payload, false, audio),
      R"({"type":"committed","text":"周一","candidates":[{"text":"周一","source":"llm"},{"text":"Monday","source":"raw","tokens":[{"text":"M","offset_ms":0},{"text":"on","offset_ms":80},{"text":"da","offset_ms":320},{"text":"y"}]}],"ime":false,"start_ms":1000,"end_ms":1500})");
  const auto untimed = vinput::client::SerializeCommittedEvent(payload, false);
  payload.candidates.back().tokens.clear();
  ExpectEq(vinput::client::SerializeCommittedEvent(payload, false), untimed);
  const auto legacy = vinput::client::SerializeCommittedEvent(payload, false, audio);
  payload.candidates.back().tokens = {{"Mon", 0}};
  ExpectEq(vinput::client::SerializeCommittedEvent(payload, false, audio), legacy);
  payload.candidates.back().tokens = {{"Monday", -1}};
  ExpectEq(vinput::client::SerializeCommittedEvent(payload, false, audio), legacy);
}

void TestSanitizeControlCharacters() {
  // 0x01 is not escapable by glaze's table and would otherwise emit NUL bytes,
  // producing invalid JSON for every receiver. It must be stripped at the boundary.
  const std::string json = vinput::client::SerializePartialEvent(std::string("a\x01\x1f\nb"), true);
  ExpectEq(json, R"({"type":"partial","text":"a\nb","ime":true})",
           "Unescapable control characters must be stripped");
}

} // namespace

int main() {
  TestSerializeStatusEvent();
  TestSerializePartialEvent();
  TestSerializeCommittedEvent();
  TestRawTokens();
  TestSanitizeControlCharacters();
  std::cout << "All client_event tests passed!\n";
  return 0;
}
