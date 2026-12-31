#include "common/llm/provider_model_cache.h"

#include <cmath>
#include <cstdint>
#include <ctime>
#include <glaze/core/common.hpp>
#include <glaze/core/meta.hpp>
#include <glaze/core/opts.hpp>
#include <glaze/core/read.hpp>
#include <glaze/core/write.hpp>
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/config/core_config.h"
#include "common/i18n.h"
#include "common/scene/postprocess_scene.h"
#include "common/utils/file_utils.h"
#include "common/utils/path_utils.h"

namespace vinput::llm {

namespace {

constexpr auto kCacheReadOpts = glz::opts{.error_on_unknown_keys = uint8_t{0}};
constexpr auto kCacheWriteOpts = glz::opts{.prettify = uint8_t{1}, .indentation_width = 2};

struct CachedProviderReadWire {
  std::vector<std::string> models;
  // Accept legacy JSON numbers serialized from double as well as integers.
  double updated_at = 0.0;
};

struct CachedProvider {
  std::vector<std::string> models;
  int64_t updated_at = 0;
};

struct ProviderModelCacheReadWire {
  std::optional<std::map<std::string, glz::raw_json>> providers;
};

struct ProviderModelCache {
  std::map<std::string, CachedProvider> providers;
};

int64_t NormalizeUpdatedAt(double value) {
  if (!std::isfinite(value) || value <= 0.0 ||
      value >= static_cast<double>(std::numeric_limits<int64_t>::max())) {
    return 0;
  }
  return static_cast<int64_t>(value);
}

} // namespace

} // namespace vinput::llm

template <> struct glz::meta<vinput::llm::CachedProviderReadWire> {
  using T = vinput::llm::CachedProviderReadWire;
  static constexpr auto value = object("models", &T::models, "updated_at", &T::updated_at);
};

template <> struct glz::meta<vinput::llm::CachedProvider> {
  using T = vinput::llm::CachedProvider;
  static constexpr auto value = object("models", &T::models, "updated_at", &T::updated_at);
};

template <> struct glz::meta<vinput::llm::ProviderModelCacheReadWire> {
  using T = vinput::llm::ProviderModelCacheReadWire;
  static constexpr auto value = object("providers", &T::providers);
};

template <> struct glz::meta<vinput::llm::ProviderModelCache> {
  using T = vinput::llm::ProviderModelCache;
  static constexpr auto value = object("providers", &T::providers);
};

namespace vinput::llm {

namespace {

bool ReadCacheFile(ProviderModelCache* out) {
  if (out == nullptr) {
    return false;
  }
  out->providers.clear();

  const auto path = vinput::path::ProviderModelCachePath();
  const auto content = vinput::file::ReadTextFile(path);
  if (!content) {
    return false;
  }

  ProviderModelCacheReadWire root;
  if (bool(glz::read<kCacheReadOpts>(root, *content))) {
    return false;
  }
  if (!root.providers.has_value()) {
    return true;
  }

  for (const auto& [pid, raw_entry] : *root.providers) {
    CachedProviderReadWire wire;
    if (bool(glz::read<kCacheReadOpts>(wire, raw_entry.str))) {
      continue;
    }
    out->providers.emplace(pid, CachedProvider{
                                    .models = std::move(wire.models),
                                    .updated_at = NormalizeUpdatedAt(wire.updated_at),
                                });
  }
  return true;
}

bool WriteCacheFile(const ProviderModelCache& data, std::string* error) {
  const auto path = vinput::path::ProviderModelCachePath();
  std::string content;
  if (bool(glz::write<kCacheWriteOpts>(data, content))) {
    if (error != nullptr) {
      *error = _("failed to serialize provider model cache");
    }
    return false;
  }
  auto res = vinput::file::AtomicWriteTextFile(path, content);
  if (!res) {
    if (error != nullptr) {
      *error = res.error();
    }
    return false;
  }
  return true;
}

void PruneOrphanedCacheProviders(ProviderModelCache* cache,
                                 const std::set<std::string>& active_provider_ids) {
  if (cache == nullptr) {
    return;
  }
  const auto erased = std::erase_if(cache->providers, [&](const auto& entry) {
    return !active_provider_ids.contains(entry.first);
  });
  if (erased == 0) {
    return;
  }
  std::string err;
  WriteCacheFile(*cache, &err);
}

std::pair<std::string, std::string> FindActiveCommandModel(const CoreConfig& config) {
  for (const auto& scene : config.scenes.definitions) {
    if (scene.id == vinput::scene::kCommandSceneId) {
      return {scene.provider_id, scene.model};
    }
  }
  return {};
}

template <typename Fn>
void AppendCachedProviderModels(const ProviderModelCache& cache,
                                const std::set<std::string>& active_provider_ids, Fn add_entry) {
  for (const auto& pid : active_provider_ids) {
    const auto it = cache.providers.find(pid);
    if (it == cache.providers.end()) {
      continue;
    }
    for (const auto& model : it->second.models) {
      add_entry(pid, model);
    }
  }
}

template <typename Fn>
void AppendSceneModels(const CoreConfig& config, const std::set<std::string>& active_provider_ids,
                       Fn add_entry) {
  for (const auto& scene : config.scenes.definitions) {
    if (!scene.provider_id.empty() && !scene.model.empty() &&
        active_provider_ids.contains(scene.provider_id)) {
      add_entry(scene.provider_id, scene.model);
    }
  }
}

} // namespace

bool SaveProviderModels(const std::string& provider_id, const std::vector<std::string>& models,
                        std::string* error) {
  if (provider_id.empty()) {
    if (error != nullptr) {
      *error = _("Provider ID cannot be empty");
    }
    return false;
  }

  ProviderModelCache cache;
  ReadCacheFile(&cache);
  cache.providers[provider_id] = CachedProvider{
      .models = models,
      .updated_at = static_cast<int64_t>(std::time(nullptr)),
  };
  return WriteCacheFile(cache, error);
}

bool RemoveProviderModels(const std::string& provider_id, std::string* error) {
  if (provider_id.empty()) {
    return true;
  }

  ProviderModelCache cache;
  if (!ReadCacheFile(&cache)) {
    return true;
  }

  if (cache.providers.erase(provider_id) > 0) {
    return WriteCacheFile(cache, error);
  }
  return true;
}

std::vector<ModelEntry> LoadActiveModels(const CoreConfig& config) {
  std::set<std::string> active_provider_ids;
  for (const auto& provider : config.llm.providers) {
    if (!provider.id.empty()) {
      active_provider_ids.insert(provider.id);
    }
  }

  ProviderModelCache cache;
  if (ReadCacheFile(&cache)) {
    PruneOrphanedCacheProviders(&cache, active_provider_ids);
  }

  const auto [active_cmd_provider, active_cmd_model] = FindActiveCommandModel(config);

  std::vector<ModelEntry> results;
  std::set<std::string> seen_pairs;

  auto add_entry = [&](const std::string& pid, const std::string& mdl) {
    if (pid.empty() || mdl.empty()) {
      return;
    }
    const std::string key = pid + "/" + mdl;
    if (seen_pairs.insert(key).second) {
      const bool is_active = (pid == active_cmd_provider && mdl == active_cmd_model);
      results.push_back(ModelEntry{
          .provider_id = pid,
          .model = mdl,
          .full_id = key,
          .active_for_command = is_active,
      });
    }
  };

  // 1. Models from active cached providers
  AppendCachedProviderModels(cache, active_provider_ids, add_entry);

  // 2. Statically configured models from scenes (e.g. __command__ or custom scenes)
  AppendSceneModels(config, active_provider_ids, add_entry);

  return results;
}

bool SetActiveCommandModel(CoreConfig* config, const std::string& provider_id,
                           const std::string& model, std::string* error) {
  if (config == nullptr) {
    if (error != nullptr) {
      *error = _("Config pointer is null");
    }
    return false;
  }

  bool found = false;
  for (auto& scene : config->scenes.definitions) {
    if (scene.id == vinput::scene::kCommandSceneId) {
      scene.provider_id = provider_id;
      scene.model = model;
      found = true;
      break;
    }
  }

  if (!found) {
    vinput::scene::Definition cmd_scene;
    cmd_scene.id = std::string(vinput::scene::kCommandSceneId);
    cmd_scene.label = std::string(vinput::scene::kCommandSceneLabelKey);
    cmd_scene.provider_id = provider_id;
    cmd_scene.model = model;
    cmd_scene.builtin = true;
    config->scenes.definitions.push_back(std::move(cmd_scene));
  }

  NormalizeCoreConfig(config);
  const bool ok = SaveCoreConfig(*config);
  if (!ok && error != nullptr) {
    *error = _("Failed to save core config");
  }
  return ok;
}

} // namespace vinput::llm
