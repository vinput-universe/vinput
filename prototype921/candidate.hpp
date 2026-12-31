// Throwaway proposal. Decode once, name fields via public Glaze member pointers.
// Keep the extension-bearing cache document until the actual write.
#include <algorithm>
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <glaze/reflection/get_name.hpp>
#include <type_traits>

#include "common/json/json_access.h"
#include "common/registry/registry_models.h"
#include "common/registry/registry_scripts.h"
using J = glz::json_t;
using Record = vinput::registry::InstalledRecord;
using Model = RemoteModelEntry;
using Script = vinput::script::RegistryEntry;
using Env = vinput::script::EnvSpec;
template <> struct glz::meta<Record> {
  static constexpr auto value =
      object(&Record::kind, &Record::version, &Record::sha256,
             glz::get_name<&Record::installed_at>(),
             [](const Record& r) { return static_cast<double>(r.installed_at); });
};
namespace proposed {
using namespace vinput::json;
template <auto field, class T> void assign(T& dst, const J& src) {
  constexpr auto name = glz::get_name<field>();
  auto& value = dst.*field;
  using V = std::decay_t<decltype(value)>;
  if constexpr (std::is_same_v<V, std::string>)
    value = String(src, name);
  else if constexpr (std::is_same_v<V, bool>)
    value = Bool(src, name);
  else if constexpr (std::is_same_v<V, uint64_t>) {
    const double n = Number(src, name);
    if (std::isfinite(n) && std::trunc(n) == n && n >= -0x1p63 && n < 0x1p63)
      value = static_cast<uint64_t>(static_cast<int64_t>(n));
  } else if constexpr (std::is_same_v<V, std::vector<std::string>>) {
    value = Strings(src, name);
    std::erase(value, std::string{});
  } else if constexpr (std::is_same_v<V, J>) {
    if (auto* node = Find(src, name))
      value = *node;
  } else
    static_assert(std::is_same_v<V, void>);
}
template <auto... fields, class T> void read(T& dst, const J& src) {
  (assign<fields>(dst, src), ...);
}
bool decode(const J& j, Script& s) {
  using T = Script;
  read<&T::id, &T::short_id, &T::version, &T::sha256, &T::vinput_version, &T::stream,
       &T::supports_token_timestamps, &T::command, &T::script_urls, &T::readme_url>(s, j);
  if (s.id.empty() || s.command.empty() || s.script_urls.empty())
    return false;
  const auto* envs = Find(j, glz::get_name<&T::envs>());
  if (envs && envs->is_array())
    for (const auto& e : envs->get_array()) {
      Env env;
      read<&Env::name, &Env::required>(env, e);
      if (!env.name.empty())
        s.envs.push_back(std::move(env));
    }
  return true;
}
bool decode(const J& j, Model& m) {
  using T = Model;
  read<&T::id, &T::short_id, &T::urls, &T::sha256, &T::size_bytes, &T::language, &T::vinput_model>(
      m, j);
  return !m.id.empty() && !m.urls.empty();
}
template <class T> std::vector<T> registry(const std::string& input, std::string& error) {
  const std::string label = std::is_same_v<T, Script> ? "script registry JSON" : "registry JSON";
  J doc;
  if (auto ec = glz::read_json(doc, input); bool(ec)) {
    error = "failed to parse " + label + ": " + glz::format_error(ec, input);
    return {};
  }
  const auto* a = Find(doc, "items");
  if (!a || !a->is_array()) {
    error = label + (a ? " is missing array field 'items'"
                       : " is not an object or is missing array field 'items'");
    return {};
  }
  std::vector<T> v;
  for (auto& node : a->get_array()) {
    T item;
    if (decode(node, item))
      v.push_back(std::move(item));
  }
  return v;
}
struct Manifest {
  int version = 1;
  std::map<std::string, Record> resources;
};
std::string manifest(const std::string& input) {
  J root;
  Manifest manifest;
  auto& records = manifest.resources;
  if (!glz::read_json(root, input)) {
    const auto* a = Find(root, "resources");
    if (a && a->is_object())
      for (const auto& [id, j] : a->get_object()) {
        if (!j.is_object())
          continue;
        auto& e = records[id];
        e.id = id;
        read<&Record::kind, &Record::version, &Record::sha256, &Record::installed_at>(e, j);
      }
  }
  std::string output;
  if (glz::write_json(manifest, output))
    std::abort();
  return output;
}
struct NewEntry {
  std::vector<std::string> models;
  int64_t updated_at;
};
std::string cache(std::string op, const std::string& s) {
  J doc;
  if (glz::read_json(doc, s) || !doc.is_object())
    doc = EmptyObject();
  auto* providers = Find(doc, "providers");
  if (op == "save") {
    if (!providers || !providers->is_object())
      providers = &(doc["providers"] = EmptyObject());
    const auto patch = glz::write_json(NewEntry{{"new"}, 1}).value();
    J target;
    if (glz::read_json(target, patch))
      std::abort();
    (*providers)["p"] = std::move(target);
  } else if (op == "remove") {
    if (!providers || !providers->is_object() || providers->get_object().erase("p") == 0)
      return s;
  } else {
    std::vector<std::string> list;
    bool prune = false;
    if (providers && providers->is_object()) {
      auto& entries = providers->get_object();
      prune = std::erase_if(entries,
                            [](const auto& e) { return e.first != "p" && e.first != "q"; }) != 0;
      for (const auto& [id, item] : entries)
        for (const auto& model : Strings(item, "models")) {
          auto key = id + "/" + model;
          if (!model.empty() && std::find(list.begin(), list.end(), key) == list.end())
            list.push_back(key);
        }
    }
    return glz::write_json(list).value() + "\n" + (prune ? ToText(doc) : s);
  }
  return ToText(doc);
}
} // namespace proposed
