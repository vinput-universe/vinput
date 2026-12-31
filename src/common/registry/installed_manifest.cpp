#include "common/registry/installed_manifest.h"

#include <cstdint>
#include <filesystem>
#include <glaze/core/common.hpp>
#include <glaze/core/meta.hpp>
#include <glaze/core/opts.hpp>
#include <glaze/core/write.hpp>
#include <glaze/json/json_t.hpp>
#include <glaze/json/read.hpp>
#include <glaze/reflection/get_name.hpp>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/json/json_access.h"
#include "common/registry/registry_json.h"
#include "common/utils/file_utils.h"
#include "common/utils/path_utils.h"
#include "common/utils/time_utils.h"

// The map already stores the ID. Keep the legacy double representation of installed_at.
template <> struct glz::meta<vinput::registry::InstalledRecord> {
  using T = vinput::registry::InstalledRecord;
  static constexpr auto value = object(
      glz::get_name<&T::installed_at>(),
      [](const T& r) { return static_cast<double>(r.installed_at); }, &T::kind, &T::sha256,
      &T::version);
};

namespace {

// Borrow the map for synchronous writes and keep the old sorted JSON key order.
struct ManifestView {
  const std::map<std::string, vinput::registry::InstalledRecord>* resources;
  int version = 1;
};

} // namespace

template <> struct glz::meta<ManifestView> {
  static constexpr auto value = object(&ManifestView::resources, &ManifestView::version);
};

namespace vinput::registry {

namespace {

constexpr auto kManifestWriteOpts = glz::opts{.prettify = uint8_t{1}, .indentation_width = 2};

std::filesystem::path ResolveManifestPath(const std::filesystem::path& path) {
  if (!path.empty()) {
    return path;
  }
  return vinput::path::InstalledManifestCachePath();
}

} // namespace

InstalledManifest InstalledManifest::Load(const std::filesystem::path& path) {
  InstalledManifest manifest;
  const auto actual_path = ResolveManifestPath(path);

  const auto content = vinput::file::ReadTextFile(actual_path);
  if (!content) {
    return manifest;
  }

  glz::json_t root;
  if (bool(glz::read_json(root, *content))) {
    return manifest;
  }
  const auto* resources = vinput::json::Find(root, "resources");
  if (resources == nullptr || !resources->is_object()) {
    return manifest;
  }

  using T = InstalledRecord;
  for (const auto& [id, item] : resources->get_object()) {
    if (!item.is_object()) {
      continue;
    }
    T record;
    ReadFields<&T::kind, &T::version, &T::sha256>(record, item);
    record.id = id;
    record.installed_at = static_cast<uint64_t>(vinput::json::Int64(item, "installed_at", 0));
    manifest.records_.emplace(id, std::move(record));
  }

  return manifest;
}

bool InstalledManifest::Save(const std::filesystem::path& path, std::string* error) const {
  const auto actual_path = ResolveManifestPath(path);

  const ManifestView root{.resources = &records_};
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
