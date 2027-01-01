#pragma once

#include <cstdint>
#include <filesystem>
#include <glaze/json/json_t.hpp>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "common/utils/expected.h"

struct ModelInfo {
  std::string backend;    // e.g. "sherpa-offline", "sherpa-streaming"
  std::string runtime;    // "online" or "offline"
  std::string family;     // sherpa-onnx C API family
  std::string model_type; // compatibility alias for family
  std::string language = "auto";
  bool supports_hotwords = false;
  bool supports_token_timestamps = false;
  uint64_t size_bytes = 0;
  // Streaming models load one token-file snapshot. Validation and the backend
  // consume this snapshot; offline models retain their token-file path.
  std::string tokens_buf;
  // All file paths (absolute), keyed by role:
  //   "model", "tokens", "encoder", "decoder", "joiner",
  //   "preprocessor", "uncached_decoder", "cached_decoder", "merged_decoder"
  std::map<std::string, std::string> files;
  // Rejected file paths from metadata that resolved outside the model root.
  std::map<std::string, std::string> rejected_files;
  // Engine specific knobs discovered at runtime from vinput-model.json.
  glz::json_t recognizer_config = glz::json_t(glz::json_t::object_t{});
  glz::json_t model_config = glz::json_t(glz::json_t::object_t{});

  // Borrow the stored path (or a shared empty string). Keep this ModelInfo and
  // its file entries alive and unchanged while using returned c_str pointers.
  [[nodiscard]] const std::string& File(const std::string& key) const {
    static const std::string empty;
    const auto it = files.find(key);
    return it != files.end() ? it->second : empty;
  }
  [[nodiscard]] std::string RuntimeLanguageHint() const;
};

enum class ModelState : std::uint8_t { Installed, Active, Broken };

struct ModelSummary {
  std::string id;
  ModelState state = ModelState::Installed;
  std::string model_type;
  std::string language;
  bool supports_hotwords = false;
  bool supports_token_timestamps = false;
  uint64_t size_bytes = 0;
};

class ModelManager {
public:
  explicit ModelManager(const std::string& base_dir = "");

  // Read and validate an installed model, returning the metadata used by the checks.
  [[nodiscard]] vinput::Expected<ModelInfo> Load(const std::string& model_id) const;
  [[nodiscard]] std::vector<std::string> ListModels() const;

  // List all local models with their states
  [[nodiscard]] std::vector<ModelSummary> ListDetailed(const std::string& active_model) const;
  // Remove a model directory
  [[nodiscard]] vinput::Expected<void> Remove(const std::string& model_id) const;
  // Normalize base_dir (expand ~)
  static std::filesystem::path NormalizeBaseDir(const std::string& raw_path);
  [[nodiscard]] static bool IsModelNamespace(std::string_view id);
  static std::filesystem::path RelativePathForId(std::string_view model_id);
  static std::string IdFromRelativePath(const std::filesystem::path& relative_path);
  [[nodiscard]] std::filesystem::path ModelDir(std::string_view model_id) const;

private:
  std::string base_dir_;
};

/**
 * @brief Formats raw offline ASR decoding errors into user-friendly actionable diagnostics.
 *
 * Checks if the underlying error is caused by ONNX tensor Reshape failure (characteristic of
 * attention matrix overflow on excessive audio length in offline Zipformer architectures).
 * If so, generates a localized error message reporting audio duration and actionable advice.
 * Unrelated errors are preserved verbatim without false attribution to recording duration.
 *
 * @param raw_error Raw exception message string from offline ASR inference.
 * @param duration_sec Approximate length of the audio recording in seconds.
 * @return Localized actionable diagnostic string, or verbatim raw_error if unrelated.
 */
std::string FormatOfflineAsrError(std::string_view raw_error, double duration_sec);
