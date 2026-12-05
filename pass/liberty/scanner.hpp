// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string_view>

#include "text_scan.hpp"

namespace livehd::liberty {

// The opening quote is at open. Escaped quotes and line continuations are
// part of the payload. Leave unescaping to the caller.
inline size_t quoted_end(std::string_view text, size_t open) {
  for (size_t at = find_any<'"', '\\'>(text, open + 1); at != text.npos; at = find_any<'"', '\\'>(text, at + 2)) {
    if (text[at] == '"') {
      return at;
    }
    if (at + 1 == text.size()) {
      break;
    }
  }
  return text.npos;
}

}  // namespace livehd::liberty
