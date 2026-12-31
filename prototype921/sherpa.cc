#include <fstream>
#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <iostream>
#include <sherpa-onnx/c-api/cxx-api.h>
using namespace sherpa_onnx::cxx;
constexpr glz::opts opts{.error_on_unknown_keys = false};
using J = glz::json_t;
template <class T> bool readConfig(J& j, T& target) {
  auto s = glz::write_json(j).value();
  return !glz::read<opts>(target, s);
}
bool subset(const J& expected, const J& actual) {
  if (expected.is_object()) {
    for (const auto& [k, v] : expected.get_object()) {
      if (!actual.contains(k) || !subset(v, actual[k])) {
        std::cout << " mismatch=" << k;
        return false;
      }
    }
    return true;
  }
  if (expected.is_number() && actual.is_number())
    return std::abs(expected.get_number() - actual.get_number()) < 0.00001;
  return glz::write_json(expected).value() == glz::write_json(actual).value();
}
template <class T> bool run(J vm) {
  T direct{}, normalized{};
  auto& m = vm["model"];
  auto& r = vm["recognizer"];
  std::cout << vm["family"].get_string() << " direct_rec=" << readConfig(r, direct)
            << " direct_model=" << readConfig(m, direct.model_config);
  T stripped{};
  auto m0=m, r0=r;
  m0.get_object().erase("tokens_buf_size");
  m0.get_object().erase("bpe_model");
  r0.get_object().erase("hotwords_buf_size");
  std::cout << " strip_only=" << (readConfig(r0,stripped)&&readConfig(m0,stripped.model_config));
  if (m.contains("debug") && m["debug"].is_number())
    m["debug"] = m["debug"].get_number() != 0;
  if (r.contains("enable_endpoint") && r["enable_endpoint"].is_number())
    r["enable_endpoint"] = r["enable_endpoint"].get_number() != 0;
  const bool ok = readConfig(r, normalized) && readConfig(m, normalized.model_config);
  std::cout << " bool_only=" << ok;
  m.get_object().erase("tokens_buf_size");
  m.get_object().erase("bpe_model");
  r.get_object().erase("hotwords_buf_size");
  J out;
  auto s = glz::write_json(normalized).value();
  bool match = ok && !glz::read_json(out, s) && subset(r, out) && subset(m, out["model_config"]);
  std::cout << " normalized=" << ok << " roundtrip=" << match << '\n';
  return match;
}
int main() {
  std::ifstream file("/tmp/catalog/models.json");
  std::string data((std::istreambuf_iterator<char>(file)), {});
  J root;
  if (glz::read_json(root, data))
    return 2;
  int count = 0;
  for (auto& item : root["items"].get_array()) {
    auto& v = item["vinput_model"];
    count += v["runtime"].get_string() == "online" ? run<OnlineRecognizerConfig>(v)
                                                   : run<OfflineRecognizerConfig>(v);
  }
  std::cout << "matched=" << count
            << " endpoint_default=" << OnlineRecognizerConfig{}.enable_endpoint
            << " qwen_max_new_tokens_default="
            << OfflineRecognizerConfig{}.model_config.qwen3_asr.max_new_tokens << '\n';
  return count==7?0:3;
}
