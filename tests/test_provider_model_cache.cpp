#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <string>
#include <vector>

#include "common/config/core_config_types.h"
#include "common/llm/provider_model_cache.h"
#include "common/scene/postprocess_scene.h"
#include "common/utils/file_utils.h"
#include "common/utils/path_utils.h"

#include "scoped_xdg_config.h"

namespace {

void ExpectTrue(bool condition, const std::string& message) {
  if (!condition) {
    std::cerr << "ExpectTrue failed: " << message << "\n";
    std::abort();
  }
}

void WriteCache(const std::string& json_text) {
  const auto path = vinput::path::ProviderModelCachePath();
  std::filesystem::create_directories(path.parent_path());
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << json_text;
  out.close();
}

void TestSaveLoadPruneAndRemove() {
  const vinput::test::ScopedXdgConfigDir cache_dir("vinput_test_provider_cache", "XDG_CACHE_HOME");

  std::string error;
  ExpectTrue(!vinput::llm::SaveProviderModels("", {"m1"}, &error) && !error.empty(),
             "Empty provider id must fail");

  error.clear();
  ExpectTrue(vinput::llm::SaveProviderModels("openai", {"gpt-4o", "gpt-4o-mini"}, &error),
             "Save openai models failed: " + error);
  ExpectTrue(vinput::llm::SaveProviderModels("orphan", {"legacy-model"}, &error),
             "Save orphan models failed: " + error);

  CoreConfig config;
  LlmProvider provider;
  provider.id = "openai";
  config.llm.providers = {provider};

  vinput::scene::Definition cmd_scene;
  cmd_scene.id = std::string(vinput::scene::kCommandSceneId);
  cmd_scene.provider_id = "openai";
  cmd_scene.model = "gpt-4o-mini";
  vinput::scene::Definition extra_scene;
  extra_scene.id = "custom";
  extra_scene.provider_id = "openai";
  extra_scene.model = "o3-mini";
  config.scenes.definitions = {cmd_scene, extra_scene};

  const auto loaded = vinput::llm::LoadActiveModels(config);
  ExpectTrue(loaded.size() == 3, "Expected 3 deduplicated active models");
  ExpectTrue(loaded[0].full_id == "openai/gpt-4o" && !loaded[0].active_for_command,
             "First cached model mismatch");
  ExpectTrue(loaded[1].full_id == "openai/gpt-4o-mini" && loaded[1].active_for_command,
             "Command active model flag mismatch");
  ExpectTrue(loaded[2].full_id == "openai/o3-mini" && !loaded[2].active_for_command,
             "Static scene model must be appended");

  const auto saved_text = vinput::file::ReadTextFile(vinput::path::ProviderModelCachePath());
  ExpectTrue(saved_text.has_value() && saved_text->find("orphan") == std::string::npos,
             "Orphaned cached provider must be pruned on disk");

  ExpectTrue(vinput::llm::RemoveProviderModels("openai", &error),
             "RemoveProviderModels failed: " + error);
  const auto after_remove = vinput::llm::LoadActiveModels(config);
  ExpectTrue(after_remove.size() == 2,
             "Only static scene models should remain after removing cached provider");
}

void TestResilienceWithLegacyAndMalformedEntries() {
  const vinput::test::ScopedXdgConfigDir cache_dir("vinput_test_provider_cache_res",
                                                   "XDG_CACHE_HOME");

  WriteCache(R"json({
  "extra_root": 1,
  "providers": {
    "openai": {
      "models": ["gpt-4.1", ""],
      "updated_at": 1700000000.0,
      "extra": "ignored"
    },
    "broken_scalar": 99,
    "broken_models": {
      "models": "not-an-array"
    }
  }
})json");

  CoreConfig config;
  LlmProvider p1;
  p1.id = "openai";
  LlmProvider p2;
  p2.id = "broken_scalar";
  LlmProvider p3;
  p3.id = "broken_models";
  config.llm.providers = {p1, p2, p3};

  const auto models = vinput::llm::LoadActiveModels(config);
  ExpectTrue(models.size() == 1 && models[0].full_id == "openai/gpt-4.1",
             "Valid provider models must survive malformed sibling entries");

  WriteCache("{corrupt json");
  const auto after_corrupt = vinput::llm::LoadActiveModels(config);
  ExpectTrue(after_corrupt.empty(), "Corrupt cache file must fall back cleanly to empty");
}

} // namespace

int main() {
  TestSaveLoadPruneAndRemove();
  TestResilienceWithLegacyAndMalformedEntries();
  std::cout << "All provider_model_cache tests passed!\n";
  return 0;
}
