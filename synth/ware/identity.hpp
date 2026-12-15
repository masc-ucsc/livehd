// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <charconv>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>

namespace livehd::ware {

// What a generated cell is for, carried by its instance name:
//   _g_<role>_r<row>_c<column>_<serial>
// The name survives a Verilog or DEF round trip, where graph attributes do not. The occurrence of the block is the
// enclosing instance path. Row and column are logical positions (a stage or word, and a bit), never coordinates.
// Storage bits keep their source name (`_mem[row][bit]`): equivalence checking pairs state by it.
struct Identity {
  std::string_view role;
  uint32_t row = 0, column = 0;
  [[nodiscard]] uint64_t slot() const { return (uint64_t{row} << 32) | column; }
};

inline constexpr std::string_view kIdentityPrefix = "_g_";

inline std::string instance_name(std::string_view role, uint32_t row, uint32_t column, uint64_t serial) {
  return std::format("{}{}_r{}_c{}_{}", kIdentityPrefix, role, row, column, serial);
}

// The identity in the last component of an instance path, nothing for a cell no generator named.
inline std::optional<Identity> identify(std::string_view path) {
  // A storage bit has '.' only in front of its last component, a generated name has none.
  if (const auto cut = path.find_last_of("./"); cut != std::string_view::npos) {
    path.remove_prefix(cut + 1);
  }
  if (path.starts_with("\\")) {
    path.remove_prefix(1);
  }
  if (!path.starts_with(kIdentityPrefix)) {
    return std::nullopt;
  }
  path.remove_prefix(kIdentityPrefix.size());
  // From the back: a role may hold an underscore.
  const auto take = [&](std::string_view mark, uint32_t& value) {
    const auto at = path.rfind(mark);
    if (at == std::string_view::npos) {
      return false;
    }
    const auto text = path.substr(at + mark.size());
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size()) {
      return false;
    }
    path = path.substr(0, at);
    return true;
  };
  Identity id;
  uint32_t serial = 0;
  if (!take("_", serial) || !take("_c", id.column) || !take("_r", id.row) || path.empty()) {
    return std::nullopt;
  }
  id.role = path;
  return id;
}
}  // namespace livehd::ware
