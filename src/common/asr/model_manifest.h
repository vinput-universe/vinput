#pragma once

#include <cstdint>
#include <glaze/json/json_t.hpp>
#include <string>

#include "common/json/json_access.h"

// Common top-level model metadata shared by the registry and local model readers.
// Engine-specific recognizer/model sections remain dynamic until the engine adapter owns them.
struct ModelManifest {
  std::string backend;
  std::string runtime;
  std::string family;
  std::string language = "auto";
  bool supports_hotwords = false;
  bool supports_token_timestamps = false;
  uint64_t size_bytes = 0;
};

namespace vinput::asr {

// Lenient metadata reader used when loading a model. Invalid individual values fall back
// to the defaults above, matching the historical ModelInfo and registry behavior.
[[nodiscard]] inline ModelManifest ReadModelManifest(const glz::json_t& object) {
  ModelManifest manifest;
  manifest.backend = vinput::json::String(object, "backend");
  manifest.runtime = vinput::json::String(object, "runtime");
  manifest.family = vinput::json::String(object, "family");
  manifest.language = vinput::json::String(object, "language", "auto");
  manifest.supports_hotwords = vinput::json::Bool(object, "supports_hotwords");
  manifest.supports_token_timestamps = vinput::json::Bool(object, "supports_token_timestamps");
  manifest.size_bytes = static_cast<uint64_t>(vinput::json::Int64(object, "size_bytes", 0));
  return manifest;
}

// Summary listing has a stricter historical contract: malformed display fields mark a model
// Broken while other unknown or mistyped optional fields remain tolerated elsewhere.
[[nodiscard]] inline bool HasValidSummaryMetadata(const glz::json_t& object) {
  if (!object.is_object()) {
    return false;
  }
  const auto* family = vinput::json::Find(object, "family");
  const auto* language = vinput::json::Find(object, "language");
  const auto* hotwords = vinput::json::Find(object, "supports_hotwords");
  const auto* size = vinput::json::Find(object, "size_bytes");
  return (family == nullptr || family->is_string()) &&
         (language == nullptr || language->is_string()) &&
         (hotwords == nullptr || hotwords->is_boolean()) && (size == nullptr || size->is_number());
}

} // namespace vinput::asr
