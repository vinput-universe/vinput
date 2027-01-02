#pragma once

#include <cstddef>
#include <string_view>
#include <unicodelib_encodings.h>

namespace vinput::test {

inline bool IsValidUtf8(std::string_view text) {
  std::size_t offset = 0;
  while (offset < text.size()) {
    std::size_t bytes = 0;
    char32_t cp = 0;
    if (!unicode::utf8::decode_codepoint(text.data() + offset, text.size() - offset, bytes, cp) ||
        bytes == 0) {
      return false;
    }
    offset += bytes;
  }
  return true;
}

} // namespace vinput::test
