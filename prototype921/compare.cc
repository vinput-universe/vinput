// Standalone CI probe. Include actual private parsers without editing production.
#include <fstream>
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <iostream>
#include <iterator>

#include "common/config/core_config_types.h"
#include "common/utils/path_utils.h"
#ifdef TYPED
#include "typed.hpp"
#elif defined(CANDIDATE)
#include "candidate.hpp"
#else
#include "common/llm/provider_model_cache.cpp"
#include "common/registry/installed_manifest.cpp"
#include "common/registry/registry_models.cpp"
#include "common/registry/registry_scripts.cpp"
#endif
int main(int argc, char** argv) {
  if (argc != 2)
    return 2;
  std::string op = argv[1], error;
  std::string s((std::istreambuf_iterator<char>(std::cin)), {});
  if (op == "script" || op == "model") {
#ifdef CANDIDATE
    auto output = op == "script" ? glz::write_json(proposed::registry<Script>(s, error))
                                 : glz::write_json(proposed::registry<Model>(s, error));
#else
    auto output = op == "script" ? glz::write_json(vinput::script::ParseRegistryJson(s, &error))
                                 : glz::write_json(ParseRegistryJson(s, &error));
#endif
    if (!output)
      return 3;
    std::cout << glz::write_json(error).value() << '\n' << output.value();
    return 0;
  }
#ifdef CANDIDATE
  std::cout << (op == "manifest" ? proposed::manifest(s) : proposed::cache(op, s));
#else
  const bool manifest = op == "manifest";
  const auto path = manifest ? vinput::path::InstalledManifestCachePath()
                             : vinput::path::ProviderModelCachePath();
  std::filesystem::create_directories(path.parent_path());
  if (!s.empty())
    std::ofstream(path) << s;
  if (manifest) {
    auto loaded = vinput::registry::InstalledManifest::Load(path);
    for (auto& item : loaded.List())
      if (!loaded.Get(item.id))
        return 4;
    if (!loaded.Save(path, &error))
      return 5;
  } else if (op == "save") {
    if (!vinput::llm::SaveProviderModels("p", {"new"}, &error))
      return 6;
  } else if (op == "remove") {
    if (!vinput::llm::RemoveProviderModels("p", &error))
      return 7;
  } else {
    CoreConfig c;
    c.llm.providers.emplace_back().id = "p";
    c.llm.providers.emplace_back().id = "q";
    if (op == "scenes") {
      for (auto id : {"__command__", "custom", "unknown"}) {
        auto& def = c.scenes.definitions.emplace_back();
        def.id = id;
        def.provider_id = def.id == "unknown" ? "z" : "q";
        def.model = def.id == "__command__" ? "cmd" : "extra";
      }
      std::cout << glz::write_json(vinput::llm::LoadActiveModels(c)).value() << '\n';
    } else {
    std::vector<std::string> models;
    for (auto& m : vinput::llm::LoadActiveModels(c))
      models.push_back(m.full_id);
    std::cout << glz::write_json(models).value() << '\n';
    }
  }
  if (std::filesystem::exists(path))
    std::cout << std::ifstream(path).rdbuf();
#endif
}
