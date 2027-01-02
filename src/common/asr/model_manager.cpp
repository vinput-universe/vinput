#include "common/asr/model_manager.h"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fmt/printf.h>
#include <fstream>
#include <glaze/core/common.hpp>
#include <glaze/json/json_t.hpp>
#include <glaze/json/read.hpp>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "common/asr/model_manifest.h"
#include "common/i18n.h"
#include "common/json/json_access.h"
#include "common/utils/expected.h"
#include "common/utils/file_utils.h"
#include "common/utils/path_utils.h"
#include "common/utils/string_utils.h"

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Helpers: parse vinput-model.json into ModelInfo
// ---------------------------------------------------------------------------

namespace {

bool IsValidModelSegment(std::string_view segment) {
  return !segment.empty() && segment != "." && segment != "..";
}

bool LooksLikeRuntimeLanguage(std::string_view value) {
  return !value.empty() && value != "multilingual" &&
         std::ranges::all_of(value, [](char c) { return (c >= 'a' && c <= 'z') || c == '-'; });
}

std::optional<std::string> FamilyLanguageField(const glz::json_t& family_config) {
  for (const std::string_view field : {"language", "src_lang"}) {
    if (const auto* node = vinput::json::Find(family_config, field);
        node != nullptr && node->is_string()) {
      return node->get<std::string>();
    }
  }
  return std::nullopt;
}

std::vector<std::string> SplitModelId(std::string_view model_id) {
  if (!IsValidModelSegment(model_id) || model_id.find('/') != std::string_view::npos ||
      model_id.find('\\') != std::string_view::npos) {
    return {};
  }

  const auto tokens = vinput::str::Split(model_id, '.');
  if (tokens.size() < 3 || tokens.front() != "model") {
    return {};
  }

  std::vector<std::string> raw_segments;
  raw_segments.reserve(tokens.size());
  for (const auto& token : tokens) {
    if (!IsValidModelSegment(token)) {
      return {};
    }
    raw_segments.emplace_back(token);
  }

  const std::string& source = raw_segments[1];
  std::string name;
  for (std::size_t i = 2; i < raw_segments.size(); ++i) {
    if (!name.empty()) {
      name += '.';
    }
    name += raw_segments[i];
  }
  if (source.empty() || name.empty()) {
    return {};
  }

  return {"model", source, name};
}

// Scan one engine directory for installed models. Kept separate from
// ForEachInstalledModelDir so the two traversal levels never nest lexically.
template <typename Fn>
void ForEachModelInEngineDir(const fs::path& engine_dir, const std::string& engine_name, Fn fn) {
  std::error_code ec;
  for (const auto& model_entry : fs::directory_iterator(engine_dir, ec)) {
    if (ec) {
      ec.clear();
      break;
    }
    if (!model_entry.is_directory(ec) || ec) {
      ec.clear();
      continue;
    }
    const auto& model_dir = model_entry.path();
    const std::string model_name = model_dir.filename().string();
    if (model_name.empty() || model_name == "." || model_name == ".." ||
        model_name.front() == '.') {
      continue;
    }

    const fs::path relative_path = fs::path(engine_name) / model_name;
    const std::string model_id = ModelManager::IdFromRelativePath(relative_path);
    if (model_id.empty()) {
      continue;
    }

    const fs::path json_path = model_dir / "vinput-model.json";
    if (!fs::is_regular_file(json_path, ec) || ec) {
      ec.clear();
      continue;
    }

    fn(model_id, model_dir, json_path);
  }
}

// Walk only the install layout produced by ModelRepository::InstallModel:
//   <base>/<engine>/<name>/vinput-model.json
// corresponding to id model.<engine>.<name>. Never recurse into model file trees.
template <typename Fn> void ForEachInstalledModelDir(const std::string& base_dir, Fn fn) {
  const auto root = fs::path(base_dir);
  std::error_code ec;
  if (!fs::exists(root, ec) || ec || !fs::is_directory(root, ec) || ec) {
    return;
  }

  for (const auto& engine_entry : fs::directory_iterator(root, ec)) {
    if (ec) {
      return;
    }
    if (!engine_entry.is_directory(ec) || ec) {
      ec.clear();
      continue;
    }
    const auto& engine_dir = engine_entry.path();
    const std::string engine_name = engine_dir.filename().string();
    if (engine_name.empty() || engine_name == "." || engine_name == ".." ||
        engine_name.front() == '.') {
      continue;
    }

    ForEachModelInEngineDir(engine_dir, engine_name, fn);
  }
}

vinput::Expected<fs::path> ResolveModelMetadataPath(const fs::path& model_dir,
                                                    const fs::path& model_root,
                                                    const std::string& raw_path) {
  std::error_code ec;
  fs::path candidate = fs::weakly_canonical(model_dir / fs::path(raw_path), ec);
  if (ec) {
    return vinput::UnexpectedError("failed to resolve path '" + raw_path + "': " + ec.message());
  }
  if (!vinput::path::IsPathWithinRoot(candidate, model_root)) {
    return vinput::UnexpectedError("path escapes model directory: " + raw_path);
  }
  return candidate;
}

void ResolveModelFileField(const fs::path& dir, const fs::path& model_root, const glz::json_t& obj,
                           std::string_view field, std::string_view file_key, ModelInfo& info) {
  const std::string raw_path = vinput::json::String(obj, field);
  if (raw_path.empty()) {
    return;
  }
  const auto resolved_path = ResolveModelMetadataPath(dir, model_root, raw_path);
  if (!resolved_path) {
    info.rejected_files[std::string(file_key)] = raw_path;
    return;
  }
  info.files[std::string(file_key)] = resolved_path->string();
}

void ResolveRecognizerFiles(const fs::path& dir, const fs::path& model_root, ModelInfo& info) {
  const auto& recognizer = info.recognizer_config;
  const auto& lm = vinput::json::Object(recognizer, "lm_config");
  ResolveModelFileField(dir, model_root, lm, "model", "lm", info);
  ResolveModelFileField(dir, model_root, recognizer, "hotwords_file", "hotwords_file", info);
  ResolveModelFileField(dir, model_root, recognizer, "rule_fsts", "rule_fsts", info);
  ResolveModelFileField(dir, model_root, recognizer, "rule_fars", "rule_fars", info);

  const auto& ctc = vinput::json::Object(recognizer, "ctc_fst_decoder_config");
  ResolveModelFileField(dir, model_root, ctc, "graph", "graph", info);
  const auto& hr = vinput::json::Object(recognizer, "hr");
  ResolveModelFileField(dir, model_root, hr, "lexicon", "hr_lexicon", info);
  ResolveModelFileField(dir, model_root, hr, "rule_fsts", "hr_rule_fsts", info);
}

// Family configs contain both file paths and parameters such as language, task and prompts.
// Only fields belonging to the sherpa-onnx family configs are resolved here. Common model
// fields (for example tokens) are handled at the model root, and recognizer files separately.
constexpr std::string_view kFamilyAssetFields[] = {
    "model",           "encoder",
    "decoder",         "joiner",
    "preprocessor",    "uncached_decoder",
    "cached_decoder",  "merged_decoder",
    "encoder_adaptor", "llm",
    "embedding",       "tokenizer",
    "conv_frontend",
};

void ResolveFamilyFiles(const fs::path& dir, const fs::path& model_root, ModelInfo& info) {
  const auto& family_config = vinput::json::Object(info.model_config, info.family);
  for (const auto field : kFamilyAssetFields) {
    ResolveModelFileField(dir, model_root, family_config, field, field, info);
  }
}

vinput::Expected<ModelInfo> ParseModelJson(const fs::path& dir, const fs::path& json_path) {
  ModelInfo info;
  std::ifstream file(json_path);
  const std::string content{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};

  glz::json_t j;
  if (const auto ec = glz::read_json(j, content); bool(ec)) {
    return vinput::UnexpectedError("failed to parse '" + json_path.string() +
                                   "': " + glz::format_error(ec, content));
  }

  std::error_code root_ec;
  const fs::path model_root = fs::weakly_canonical(dir, root_ec);
  if (root_ec) {
    return vinput::UnexpectedError("failed to resolve model root '" + dir.string() +
                                   "': " + root_ec.message());
  }

  const auto manifest = vinput::asr::ReadModelManifest(j);
  info.backend = manifest.backend;
  info.runtime = manifest.runtime;
  info.family = manifest.family;
  info.model_type = manifest.family;
  info.language = manifest.language;
  info.supports_hotwords = manifest.supports_hotwords;
  info.supports_token_timestamps = manifest.supports_token_timestamps;
  info.size_bytes = manifest.size_bytes;
  info.recognizer_config = vinput::json::Object(j, "recognizer");
  info.model_config = vinput::json::Object(j, "model");

  ResolveModelFileField(dir, model_root, info.model_config, "tokens", "tokens", info);
  ResolveModelFileField(dir, model_root, info.model_config, "bpe_vocab", "bpe_vocab", info);
  ResolveModelFileField(dir, model_root, info.model_config, "bpe_model", "bpe_model", info);
  ResolveModelFileField(dir, model_root, info.model_config, "telespeech_ctc", "telespeech_ctc",
                        info);

  ResolveRecognizerFiles(dir, model_root, info);
  ResolveFamilyFiles(dir, model_root, info);

  return info;
}

vinput::Expected<fs::file_status> InspectModelPath(const fs::path& path) {
  std::error_code ec;
  const auto status = fs::status(path, ec);
  if (ec && status.type() != fs::file_type::not_found) {
    return vinput::UnexpectedError("failed to inspect model path '" + path.string() +
                                   "': " + ec.message());
  }
  return status;
}

vinput::Expected<void> ValidateStreamingTokensFile(const std::string& path) {
  if (path.empty()) {
    return vinput::UnexpectedError("vinput-model.json missing required field: model.tokens");
  }
  auto file = vinput::file::RegularFileForRead::Open(path);
  if (!file) {
    const auto& open_error = file.error();
    switch (open_error.kind) {
    case vinput::file::RegularFileOpenError::Kind::OpenFailed:
      if (open_error.error_number == ENOENT) {
        return vinput::UnexpectedError("tokens file not found: " + path);
      }
      return vinput::UnexpectedError("failed to inspect tokens file '" + path +
                                     "': " + std::strerror(open_error.error_number));
    case vinput::file::RegularFileOpenError::Kind::InspectFailed:
      return vinput::UnexpectedError("failed to inspect tokens file '" + path +
                                     "': " + std::strerror(open_error.error_number));
    case vinput::file::RegularFileOpenError::Kind::NotRegular:
      return vinput::UnexpectedError("tokens path is not a regular file: " + path);
    }
    return vinput::UnexpectedError("failed to inspect tokens file '" + path + "'");
  }
  if (file->Size() == 0) {
    return vinput::UnexpectedError("tokens file is empty: " + path);
  }
  if (file->Size() > vinput::asr::kMaxStreamingTokenFileBytes) {
    return vinput::UnexpectedError("tokens file exceeds 256 MiB limit: " + path);
  }
  return {};
}

// Validate streaming token metadata without reading file contents, and check
// that at least one model/encoder file exists.
vinput::Expected<void> ValidateModelAssets(const ModelInfo& info) {
  if (info.backend == "sherpa-streaming") {
    if (auto valid = ValidateStreamingTokensFile(info.File("tokens")); !valid) {
      return valid;
    }
  }
  constexpr std::string_view kAuxiliaryFiles[] = {
      "tokens",    "tokenizer", "bpe_vocab", "bpe_model",  "hotwords_file", "lm",
      "rule_fsts", "rule_fars", "graph",     "hr_lexicon", "hr_rule_fsts"};
  for (const auto& [key, path] : info.files) {
    if (std::ranges::find(kAuxiliaryFiles, key) != std::end(kAuxiliaryFiles)) {
      continue;
    }
    if (path.empty()) {
      continue;
    }
    const auto status = InspectModelPath(path);
    if (!status) {
      return vinput::UnexpectedError(status.error());
    }
    if (fs::exists(*status)) {
      return {};
    }
  }
  return vinput::UnexpectedError("no model/encoder files found in model directory");
}

} // namespace

std::string ModelInfo::RuntimeLanguageHint() const {
  const auto& family_config = vinput::json::Object(model_config, family);
  if (const auto hint = FamilyLanguageField(family_config); hint.has_value()) {
    return *hint;
  }
  return LooksLikeRuntimeLanguage(language) ? language : std::string{};
}

// ---------------------------------------------------------------------------
// ModelManager
// ---------------------------------------------------------------------------

// static
fs::path ModelManager::NormalizeBaseDir(const std::string& raw_path) {
  if (raw_path.empty()) {
    return vinput::path::DefaultModelBaseDir();
  }
  return vinput::path::ExpandUserPath(raw_path);
}

bool ModelManager::IsModelNamespace(std::string_view id) {
  const auto first_dot = id.find('.');
  return first_dot != std::string_view::npos && id.substr(0, first_dot) == "model";
}

fs::path ModelManager::RelativePathForId(std::string_view model_id) {
  const auto segments = SplitModelId(model_id);
  if (segments.size() != 3 || segments.front() != "model") {
    return {};
  }

  fs::path relative_path;
  for (std::size_t i = 1; i < segments.size(); ++i) {
    relative_path /= segments[i];
  }
  return relative_path;
}

std::string ModelManager::IdFromRelativePath(const std::filesystem::path& relative_path) {
  std::vector<std::string> relative_segments;
  for (const auto& component : relative_path) {
    const std::string part = component.string();
    if (part.empty() || part == "." || part == "..") {
      return {};
    }
    relative_segments.push_back(part);
  }
  if (relative_segments.size() != 2) {
    return {};
  }

  std::vector<std::string> segments = {"model"};
  segments.insert(segments.end(), relative_segments.begin(), relative_segments.end());
  std::string model_id;
  for (std::size_t i = 0; i < segments.size(); ++i) {
    if (i > 0) {
      model_id += '.';
    }
    model_id += segments[i];
  }
  return model_id;
}

fs::path ModelManager::ModelDir(std::string_view model_id) const {
  const fs::path relative_path = RelativePathForId(model_id);
  if (relative_path.empty()) {
    return {};
  }
  return fs::path(base_dir_) / relative_path;
}

ModelManager::ModelManager(const std::string& base_dir)
    : base_dir_(NormalizeBaseDir(base_dir).string()) {}

std::vector<std::string> ModelManager::ListModels() const {
  std::vector<std::string> models;
  // Install layout is fixed: models/<engine>/<name>/vinput-model.json
  // (id: model.<engine>.<name>). Only walk that shallow tree.
  ForEachInstalledModelDir(base_dir_, [&](const std::string& model_id, const fs::path&,
                                          const fs::path&) { models.push_back(model_id); });

  std::ranges::sort(models);
  models.erase(std::ranges::unique(models).begin(), models.end());
  return models;
}

std::vector<ModelSummary> ModelManager::ListDetailed(const std::string& active_model) const {
  std::vector<ModelSummary> summaries;
  // Same shallow install layout as ListModels / ModelRepository::InstallModel.
  ForEachInstalledModelDir(
      base_dir_, [&](const std::string& model_id, const fs::path&, const fs::path& json_path) {
        ModelSummary s;
        s.id = model_id;
        std::ifstream file(json_path);
        const std::string content{std::istreambuf_iterator<char>(file),
                                  std::istreambuf_iterator<char>()};
        glz::json_t j;
        if (bool(glz::read_json(j, content)) || !vinput::asr::HasValidSummaryMetadata(j)) {
          s.state = ModelState::Broken;
          summaries.push_back(std::move(s));
          return;
        }
        const auto manifest = vinput::asr::ReadModelManifest(j);
        s.model_type = manifest.family;
        s.language = manifest.language;
        s.supports_hotwords = manifest.supports_hotwords;
        s.supports_token_timestamps = manifest.supports_token_timestamps;
        s.size_bytes = manifest.size_bytes;

        s.state = (model_id == active_model) ? ModelState::Active : ModelState::Installed;
        summaries.push_back(std::move(s));
      });

  std::ranges::sort(summaries,
                    [](const ModelSummary& a, const ModelSummary& b) { return a.id < b.id; });
  return summaries;
}

vinput::Expected<ModelInfo> ModelManager::Load(const std::string& model_id) const {
  const auto dir = ModelDir(model_id);
  if (dir.empty()) {
    return vinput::UnexpectedError("invalid model id: " + model_id);
  }

  const auto dir_status = InspectModelPath(dir);
  if (!dir_status) {
    return vinput::UnexpectedError(dir_status.error());
  }
  if (!fs::is_directory(*dir_status)) {
    return vinput::UnexpectedError("model directory does not exist: " + dir.string());
  }

  const auto json_path = dir / "vinput-model.json";
  const auto json_status = InspectModelPath(json_path);
  if (!json_status) {
    return vinput::UnexpectedError(json_status.error());
  }
  if (!fs::is_regular_file(*json_status)) {
    return vinput::UnexpectedError("vinput-model.json not found in " + dir.string());
  }

  auto info_result = ParseModelJson(dir, json_path);
  if (!info_result) {
    return vinput::UnexpectedError(std::move(info_result).error());
  }
  const auto& info = *info_result;

  if (info.family.empty()) {
    return vinput::UnexpectedError("vinput-model.json missing required field: family");
  }

  if (!info.rejected_files.empty()) {
    const auto& [key, raw_path] = *info.rejected_files.begin();
    return vinput::UnexpectedError("vinput-model.json contains out-of-bounds file path for '" +
                                   key + "': " + raw_path);
  }

  const std::string text_asset_key =
      info.family == "funasr_nano" || info.family == "qwen3_asr" ? "tokenizer" : "tokens";
  const auto text_asset_path = info.File(text_asset_key);
  if (text_asset_path.empty()) {
    return vinput::UnexpectedError("vinput-model.json missing required field: model." +
                                   text_asset_key);
  }
  const auto text_asset_status = InspectModelPath(text_asset_path);
  if (!text_asset_status) {
    return vinput::UnexpectedError(text_asset_status.error());
  }
  if (!fs::exists(*text_asset_status)) {
    return vinput::UnexpectedError(text_asset_key + " file not found: " + text_asset_path);
  }

  const auto model_files = ValidateModelAssets(*info_result);
  if (!model_files) {
    return vinput::UnexpectedError(model_files.error());
  }

  return info_result;
}

vinput::Expected<void> ModelManager::Remove(const std::string& model_id) const {
  const fs::path requested_dir = ModelDir(model_id);
  if (requested_dir.empty()) {
    return vinput::UnexpectedError("invalid model id: " + model_id);
  }

  std::error_code ec;
  const auto dir = fs::weakly_canonical(requested_dir, ec);
  if (ec) {
    return vinput::UnexpectedError("failed to resolve model directory: " + ec.message());
  }
  const auto base = fs::weakly_canonical(fs::path(base_dir_), ec);
  if (ec) {
    return vinput::UnexpectedError("failed to resolve model base directory: " + ec.message());
  }

  if (!vinput::path::IsPathWithinRoot(dir, base)) {
    return vinput::UnexpectedError("invalid model id: " + model_id);
  }

  if (!fs::exists(dir)) {
    return vinput::UnexpectedError("model directory does not exist: " + dir.string());
  }

  fs::remove_all(dir, ec);
  if (ec) {
    return vinput::UnexpectedError("failed to remove model directory: " + ec.message());
  }

  return {};
}

std::string FormatOfflineAsrError(std::string_view raw_error, double duration_sec) {
  constexpr double kOfflineCapacityLimitSec = 20.0;
  const bool is_reshape_error = raw_error.find("Reshape") != std::string_view::npos ||
                                raw_error.find("cannot be reshaped") != std::string_view::npos;
  if (is_reshape_error && duration_sec > kOfflineCapacityLimitSec) {
    return fmt::sprintf(
        _("Recognition failed: audio is about %.1f seconds long, which exceeds what this offline "
          "model can reliably process. Please record in shorter segments or switch to a "
          "streaming model."),
        duration_sec);
  }
  return std::string(raw_error);
}
