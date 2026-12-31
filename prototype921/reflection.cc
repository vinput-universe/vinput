// Disposable compiler experiment. Each mode has its own translation unit.
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <iostream>

#include "common/registry/registry_models.h"
#include "common/registry/registry_scripts.h"
#if MODE == 0 || MODE == 1
namespace {
struct Local {
  std::string kind;
  int count = 0;
};
} // namespace
using Sample = Local;
#if MODE == 1
template <> struct glz::meta<Local> {
  static constexpr auto value = object(&Local::kind, &Local::count);
};
#endif
#elif MODE == 2
using Sample = vinput::script::RegistryEntry;
#elif MODE == 3
using Sample = RemoteModelEntry;
#else
using Sample = vinput::registry::InstalledRecord;
template <> struct glz::meta<Sample> {
  static constexpr auto value =
      object(&Sample::kind, &Sample::version, &Sample::sha256, &Sample::installed_at);
};
#endif
int main() {
#if MODE == 0 || MODE == 1
  std::string in = R"({"kind":"中文","count":7})";
#elif MODE == 2
  std::string in =
      R"({"id":"a","command":"cmd","envs":[{"name":"K","required":true}],"script_urls":["url"],"future":1})";
#elif MODE == 3
  std::string in =
      R"({"id":"m","urls":["url"],"size_bytes":4096,"vinput_model":{"family":"sense_voice","nested":[1,false]}})";
#else
  std::string in = R"({"id":"ignored","kind":"provider","installed_at":1700000000.0})";
#endif
  Sample value{};
  auto e = glz::read<glz::opts{.error_on_unknown_keys = false}>(value, in);
  std::string out;
  auto w = glz::write_json(value, out);
  std::cout << "MODE " << MODE << " read=" << !e << " write=" << !w << " output=" << out << '\n';
}
