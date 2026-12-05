// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "liberty_text.hpp"

#include <zlib.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>

namespace livehd::liberty {

namespace {
// How long the text is, when the file says so: a plain file's size, a .gz
// file's ISIZE trailer (the uncompressed size modulo 4 GiB of its last
// member). Only a reservation hint: a wrong one costs a regrow, never a byte.
std::size_t text_size_hint(const std::string& path, bool gz) {
  std::error_code ec;
  const auto      size = std::filesystem::file_size(path, ec);
  if (ec) {
    return 0;
  }
  if (!gz) {
    return static_cast<std::size_t>(size);
  }
  std::ifstream in(path, std::ios::binary);
  if (!in || size < 18) {
    return 0;
  }
  std::array<unsigned char, 4> tail{};
  in.seekg(-4, std::ios::end);
  in.read(reinterpret_cast<char*>(tail.data()), 4);
  if (!in) {
    return 0;
  }
  const std::uint64_t isize
      = tail[0] | (std::uint64_t{tail[1]} << 8U) | (std::uint64_t{tail[2]} << 16U) | (std::uint64_t{tail[3]} << 24U);
  // Deflate cannot expand more than about 1032:1: a larger claim is not a size.
  return isize / 1032 <= size ? static_cast<std::size_t>(isize) : 0;
}
}  // namespace

std::optional<std::string> read_liberty_file(const std::string& path, std::size_t max_bytes) {
  std::string               text;
  std::array<char, 1 << 16> block;
  const bool                gz = path.ends_with(".gz");
  // One allocation for a library of gigabytes (growing a string by doubling
  // holds two copies at every regrow), with room for the separator a caller
  // appends after a file.
  if (const auto hint = std::min(text_size_hint(path, gz), max_bytes); hint > 0 && hint < text.max_size()) {
    text.reserve(hint + 1);
  }
  if (!gz) {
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
