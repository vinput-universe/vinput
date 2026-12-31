#pragma once

#include <glaze/core/common.hpp>
#include <glaze/json/json_t.hpp>
#include <glaze/json/read.hpp>
#include <glaze/reflection/get_name.hpp>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "common/json/json_access.h"

namespace vinput::registry {

// Only explicitly selected members come from JSON. A bad field leaves its own default intact.
template <auto... Members, class T> void ReadFields(T& record, const glz::json_t& item) {
  const auto read = [&item](auto& field, std::string_view name) {
    const auto* node = json::Find(item, name);
    if (node == nullptr) {
      return;
    }
    if (const auto* value = node->get_if<std::remove_cvref_t<decltype(field)>>()) {
      field = *value;
    }
  };
  (read(record.*Members, glz::get_name<Members>()), ...);
}

inline std::vector<std::string> ReadDownloadUrls(const glz::json_t& item, std::string_view key) {
  auto urls = json::Strings(item, key);
  std::erase(urls, std::string{});
  return urls;
}

inline glz::json_t::array_t ReadItems(const std::string& content, const std::string& label,
                                      std::string* error) {
  glz::json_t root;
  if (const auto ec = glz::read_json(root, content); bool(ec)) {
    if (error != nullptr) {
      *error = "failed to parse " + label + ": " + glz::format_error(ec, content);
    }
    return {};
  }
  auto* items = json::Find(root, "items");
  if (items == nullptr || !items->is_array()) {
    if (error != nullptr) {
      *error = label + (items == nullptr ? " is not an object or is missing array field 'items'"
                                         : " is missing array field 'items'");
    }
    return {};
  }
  return std::move(items->get_array());
}

} // namespace vinput::registry
