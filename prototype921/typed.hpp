// Disposable alternative: Glaze owns the field mapping. Only required strings reject a record.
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
constexpr glz::opts tolerant{.error_on_unknown_keys=false};
struct ScriptInput {
  std::string id, command;
  J short_id, version, sha256, vinput_version, stream, supports_token_timestamps, script_urls, readme_url, envs;
};
struct ModelInput {
  std::string id;
  J short_id, urls, sha256, size_bytes, language, vinput_model;
};
struct RecordInput { J kind, version, sha256, installed_at; };
struct EnvInput { std::string name; J required; };
struct CacheInput { J models; };
// Use the original JSON parser for document errors and canonical key escaping.
// Count the cost of object->text->object separately from compatibility.
template<class T> bool project(const J& node,T& dest) {
  if(!node.is_object())return false;
  const auto s=glz::write_json(node);
  return s && !glz::read<tolerant>(dest,*s);
}
std::string str(const J& j){ return j.is_string()?j.get_string():std::string{}; }
bool flag(const J& j){ return j.is_boolean()&&j.get_boolean(); }
uint64_t integer(const J& j){
  if(!j.is_number())return 0;
  const auto n=j.get_number();
  if(std::trunc(n)!=n||n < -0x1p63|| n>=0x1p63)return 0;
  return static_cast<uint64_t>(static_cast<int64_t>(n));
}
std::vector<std::string> links(const J& j){auto v=Strings(j);std::erase(v,std::string{});return v;}
bool decode(const J& node,Script& s){
  ScriptInput in;
  if(!project(node,in)||in.id.empty()||in.command.empty())return false;
  auto urls=links(in.script_urls);
  if(urls.empty())return false;
  s={std::move(in.id),str(in.short_id),str(in.version),str(in.sha256),str(in.vinput_version),flag(in.stream),flag(in.supports_token_timestamps),std::move(in.command),std::move(urls),str(in.readme_url),{}};
  if(in.envs.is_array())for(const auto& value:in.envs.get_array()){
    EnvInput env;
    if(project(value,env)&&!env.name.empty())s.envs.push_back({std::move(env.name),flag(env.required)});
  }
  return true;
}
bool decode(const J& node,Model& m){
  ModelInput in;
  if(!project(node,in)||in.id.empty())return false;
  m={std::move(in.id),str(in.short_id),links(in.urls),str(in.sha256),integer(in.size_bytes),str(in.language),std::move(in.vinput_model)};
  return !m.urls.empty();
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
        RecordInput in;
        if(project(j,in))records[id]={id,str(in.kind),str(in.version),str(in.sha256),integer(in.installed_at)};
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
      for (const auto& [id, item] : entries){
        CacheInput in;
        if(!project(item,in))continue;
        for (const auto& model : Strings(in.models)) {
          auto key = id + "/" + model;
          if (!model.empty() && std::find(list.begin(), list.end(), key) == list.end())
            list.push_back(key);
        }
      }
    }
    return glz::write_json(list).value() + "\n" + (prune ? ToText(doc) : s);
  }
  return ToText(doc);
}
} // namespace proposed
