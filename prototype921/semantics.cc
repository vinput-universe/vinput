#include <glaze/json/read.hpp>
#include <glaze/json/write.hpp>
#include <iostream>
#include <map>
#include <vector>

#include "common/json/json_access.h"
struct Number {
  uint64_t n = 0;
};
struct Entry {
  std::vector<std::string> urls;
  bool stream = false;
};
struct Outer {
  std::vector<glz::raw_json> items;
};
struct Extra {
  std::string id;
  std::map<std::string, glz::raw_json> other;
  void retain(std::string_view key, const glz::raw_json& raw) { other[std::string(key)] = raw; }
};
template <> struct glz::meta<Extra> {
  static constexpr auto value = object(&Extra::id);
  static constexpr auto unknown_read = &Extra::retain;
  static constexpr auto unknown_write = &Extra::other;
};
constexpr glz::opts opts{.error_on_unknown_keys = false};
int main() {
  for (std::string n : {"1700000000.0", "12.5", "1.024e3", "-1", "1e80", "\"bad\"", "null",
                        "9223372036854775808", "18446744073709551615"}) {
    std::string s = "{\"n\":" + n + "}";
    Number a{};
    glz::json_t j;
    auto ec = glz::read<opts>(a, s);
    auto jc = glz::read_json(j, s);
    std::cout << "numeric " << n << " typed=" << (ec ? "error" : std::to_string(a.n));
    if (!jc && n != "9223372036854775808")
      std::cout << " main=" << static_cast<uint64_t>(vinput::json::Int64(j, "n"));
    std::cout << '\n';
  }
  for (std::string s : {R"({"urls":["a"],"x":3})", R"({"urls":["a",42,"b"]})",
                        R"({"urls":["u"],"stream":1})", R"({"urls":["u"],"stream":true})"}) {
    Entry a;
    auto ec = glz::read<opts>(a, s);
    std::cout << "record " << s << " typed=" << !ec << '\n';
  }
  for (std::string s : {R"({"items":[{"x":123}]})", R"({"it\u0065ms":[1]})",
                        R"({"items":[{"x":}]})", R"({"items":[{"x":123}]} trailing)"}) {
    Outer a, b;
    glz::json_t j;
    auto ec = glz::read<opts>(a, s);
    auto sc = glz::read<glz::opts{.error_on_unknown_keys = false, .force_conformance = true}>(b, s);
    auto jc = glz::read_json(j, s);
    std::cout << "outer " << s << " raw=" << !ec << "/" << a.items.size() << " strict=" << !sc
              << "/" << b.items.size() << " tree=" << (!jc && j.contains("items")) << '\n';
  }
  for (std::string s : {R"({"id":"a"})", R"({"id":"a","扩展":{"keep":3},"n":null})"}) {
    Extra obj;
    auto ec = glz::read<opts>(obj, s);
    s.assign(500, 'x');
    obj.id = "b";
    std::string out;
    auto wc = glz::write<glz::opts{.prettify = true, .indentation_width = 2}>(obj, out);
    glz::json_t round;
    auto rc = glz::read_json(round, out);
    std::cout << "extras read=" << !ec << " write=" << !wc << " valid=" << !rc << " output=" << out
              << '\n';
  }
}
