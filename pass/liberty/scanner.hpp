// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cctype>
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

// The index just past the comment that starts at `at`, else `at`.
inline size_t comment_end(std::string_view text, size_t at) {
  if (at + 1 >= text.size() || text[at] != '/') {
    return at;
  }
  if (text[at + 1] == '*') {
    const auto end = text.find("*/", at + 2);
    return end == text.npos ? text.size() : end + 2;
  }
  if (text[at + 1] == '/') {
    const auto end = text.find('\n', at + 2);
    return end == text.npos ? text.size() : end;
  }
  return at;
}

// Past whitespace, line continuations and comments.
inline size_t skip_blank(std::string_view text, size_t at) {
  while (at < text.size()) {
    const char c = text[at];
    if (std::isspace(static_cast<unsigned char>(c))) {
      ++at;
    } else if (c == '\\' && at + 1 < text.size() && (text[at + 1] == '\n' || text[at + 1] == '\r')) {
      at += 2;
    } else if (const auto end = comment_end(text, at); end != at) {
      at = end;
    } else {
      break;
    }
  }
  return at;
}

}  // namespace livehd::liberty
