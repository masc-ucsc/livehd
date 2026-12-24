// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "prp_library.hpp"

#include "prp_library_sources.hpp"

namespace livehd::prp_library {

std::string unit_of(std::string_view path) {
  path.remove_prefix(kRoot.size());
  if (path.ends_with(".prp")) {
    path.remove_suffix(4);
  }
  return std::string(path);
}

std::string find(std::string_view stem) {
  for (const auto& m : detail::kSources) {
    if (m.unit == stem) {
      return std::string(kRoot) + std::string(stem) + ".prp";
    }
  }
  return {};
}

std::optional<std::string_view> source(std::string_view path) {
  if (is_library_path(path)) {
    const auto unit = unit_of(path);
    for (const auto& m : detail::kSources) {
      if (m.unit == unit) {
        return m.text;
      }
    }
  }
  return std::nullopt;
}

std::vector<std::string_view> modules() {
  std::vector<std::string_view> out;
  for (const auto& m : detail::kSources) {
    out.push_back(m.unit);
  }
  return out;
}

}  // namespace livehd::prp_library
