// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_text.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <fstream>

namespace livehd::liberty {

std::optional<std::string> read_liberty_file(const std::string& path, std::size_t max_bytes) {
  std::string               text;
  std::array<char, 1 << 16> block;
  if (!path.ends_with(".gz")) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
      return std::nullopt;
    }
    while (text.size() < max_bytes) {
      const auto want = std::min<std::size_t>(block.size(), max_bytes - text.size());
      in.read(block.data(), static_cast<std::streamsize>(want));
      if (in.gcount() <= 0) {
        break;
      }
      text.append(block.data(), static_cast<std::size_t>(in.gcount()));
    }
    return text;
  }
  gzFile in = gzopen(path.c_str(), "rb");
  if (in == nullptr) {
    return std::nullopt;
  }
  int got = 0;
  while (text.size() < max_bytes) {
    const auto want = std::min<std::size_t>(block.size(), max_bytes - text.size());
    got             = gzread(in, block.data(), static_cast<unsigned>(want));
    if (got <= 0) {
      break;
    }
    text.append(block.data(), static_cast<std::size_t>(got));
  }
  const bool failed = got < 0;
  if (gzclose(in) != Z_OK || failed) {
    return std::nullopt;
  }
  return text;
}

}  // namespace livehd::liberty
