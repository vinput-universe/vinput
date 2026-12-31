#include "common/registry/installed_manifest.h"

#include <cmath>
#include <cstdint>
#include <filesystem>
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
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/utils/file_utils.h"
#include "common/utils/path_utils.h"
#include "common/utils/time_utils.h"

namespace vinput::registry {

namespace {

constexpr auto kManifestReadOpts = glz::opts{.error_on_unknown_keys = uint8_t{0}};
constexpr auto kManifestWriteOpts = glz::opts{.prettify = uint8_t{1}, .indentation_width = 2};

struct InstalledRecordReadWire {
  std::string kind;
  std::string version;
  std::string sha256;
  // Accept legacy JSON numbers serialized from double as well as integers.
  double installed_at = 0.0;
};

struct InstalledRecordWriteWire {
  std::string kind;
  std::string version;
  std::string sha256;
  uint64_t installed_at = 0;
};

struct InstalledManifestReadWire {
  std::optional<std::map<std::string, glz::raw_json>> resources;
};

struct InstalledManifestWriteWire {
  int version = 1;
  std::map<std::string, InstalledRecordWriteWire> resources;
};

uint64_t NormalizeTimestamp(double value) {
  if (!std::isfinite(value) || value <= 0.0 ||
      value >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
    return 0;
  }
  return static_cast<uint64_t>(value);
}

std::filesystem::path ResolveManifestPath(const std::filesystem::path& path) {
  if (!path.empty()) {
    return path;
  }
  return vinput::path::InstalledManifestCachePath();
}

} // namespace

} // namespace vinput::registry

template <> struct glz::meta<vinput::registry::InstalledRecordReadWire> {
  using T = vinput::registry::InstalledRecordReadWire;
  static constexpr auto value = object("kind", &T::kind, "version", &T::version, "sha256",
                                       &T::sha256, "installed_at", &T::installed_at);
};

template <> struct glz::meta<vinput::registry::InstalledRecordWriteWire> {
  using T = vinput::registry::InstalledRecordWriteWire;
  static constexpr auto value = object("kind", &T::kind, "version", &T::version, "sha256",
                                       &T::sha256, "installed_at", &T::installed_at);
};

template <> struct glz::meta<vinput::registry::InstalledManifestReadWire> {
  using T = vinput::registry::InstalledManifestReadWire;
  static constexpr auto value = object("resources", &T::resources);
};

template <> struct glz::meta<vinput::registry::InstalledManifestWriteWire> {
  using T = vinput::registry::InstalledManifestWriteWire;
  static constexpr auto value = object("version", &T::version, "resources", &T::resources);
};

namespace vinput::registry {

InstalledManifest InstalledManifest::Load(const std::filesystem::path& path) {
  InstalledManifest manifest;
  const auto actual_path = ResolveManifestPath(path);

  const auto content = vinput::file::ReadTextFile(actual_path);
  if (!content) {
    return manifest;
  }

  InstalledManifestReadWire root;
  if (bool(glz::read<kManifestReadOpts>(root, *content)) || !root.resources.has_value()) {
    return manifest;
  }

  for (const auto& [id, raw_item] : *root.resources) {
    InstalledRecordReadWire item;
    if (bool(glz::read<kManifestReadOpts>(item, raw_item.str))) {
      continue;
    }
    InstalledRecord record;
    record.id = id;
    record.kind = std::move(item.kind);
    record.version = std::move(item.version);
    record.sha256 = std::move(item.sha256);
    record.installed_at = NormalizeTimestamp(item.installed_at);
    manifest.records_.emplace(id, std::move(record));
  }

  return manifest;
}

bool InstalledManifest::Save(const std::filesystem::path& path, std::string* error) const {
  const auto actual_path = ResolveManifestPath(path);

  InstalledManifestWriteWire root;
  for (const auto& [id, record] : records_) {
    root.resources.emplace(id, InstalledRecordWriteWire{
                                   .kind = record.kind,
                                   .version = record.version,
                                   .sha256 = record.sha256,
                                   .installed_at = record.installed_at,
                               });
  }

  std::string content;
  if (bool(glz::write<kManifestWriteOpts>(root, content))) {
    if (error != nullptr) {
      *error = "failed to serialize installed manifest";
    }
    return false;
  }

  auto res = vinput::file::AtomicWriteTextFile(actual_path, content);
  if (!res) {
    if (error != nullptr) {
      *error = res.error();
    }
    return false;
  }
  return true;
}

const InstalledRecord* InstalledManifest::Get(std::string_view id) const {
  auto it = records_.find(std::string(id));
  if (it != records_.end()) {
    return &it->second;
  }
  return nullptr;
}

void InstalledManifest::RecordInstalled(const std::string& id, std::string_view kind,
                                        const std::string& version, const std::string& sha256) {
  const auto now = static_cast<uint64_t>(vinput::time::CurrentUnixTimestampSeconds());

  InstalledRecord record;
  record.id = id;
  record.kind = std::string(kind);
  record.version = version;
  record.sha256 = sha256;
  record.installed_at = now;
  records_[id] = std::move(record);
}

bool InstalledManifest::Remove(std::string_view id) {
  return records_.erase(std::string(id)) > 0;
}

std::vector<InstalledRecord> InstalledManifest::List() const {
  std::vector<InstalledRecord> list;
  list.reserve(records_.size());
  for (const auto& [id, record] : records_) {
    list.push_back(record);
  }
  return list;
}

} // namespace vinput::registry
