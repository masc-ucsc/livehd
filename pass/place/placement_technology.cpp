// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "placement_technology.hpp"

#include <array>
#include <fstream>
#include <stdexcept>

#include "hash_util.hpp"
#include "pass/liberty/timing_model.hpp"
#include "place.hpp"

namespace livehd::placement {
Technology::Technology(const std::vector<std::string>& paths, const std::string& lib, const std::array<std::string, 2>& ties)
    : lefs(paths)
    , liberty_path(lib)
    , tie_masters(ties)
    , lef(paths.empty() ? physical::Technology{} : physical::read_lef(paths))
    , cells(lib, {ties[0], ties[1]}) {
  for (const auto& gate : cells.icgs) {
    if (const auto macro = lef.macros.find(gate.name); macro != lef.macros.end()) {
      macro->second.clock_gate = true;
    }
  }
  content_hash = hash_util::fnv1a64(cells.contents);
  for (const auto& path : paths) {
    std::ifstream input(path, std::ios::binary);
    if (!input) {
      throw std::runtime_error("cannot read " + path);
    }
    std::array<char, 65536> buffer;
    while (input.read(buffer.data(), buffer.size()) || input.gcount()) {
      content_hash = hash_util::fnv1a64(std::string_view(buffer.data(), input.gcount()), content_hash);
    }
    if (!input.eof()) {
      throw std::runtime_error("incomplete LEF input: " + path);
    }
  }
}
std::shared_ptr<const liberty::timing::Library> Technology::clock_library(std::string extra_liberty) const {
  std::lock_guard lock(clock_library_mutex_);
  if (auto it = clock_libraries_.find(extra_liberty); it != clock_libraries_.end()) {
    return it->second;
  }
  auto parsed = std::make_shared<const liberty::timing::Library>(extra_liberty.empty() ? liberty::timing::parse(cells.contents)
                                                                                       : liberty::timing::parse(cells.contents + extra_liberty));
  clock_libraries_.emplace(std::move(extra_liberty), parsed);
  return parsed;
}

const Technology& Options::technology() const {
  if (!technology_cache || technology_cache->lefs != lefs || technology_cache->liberty_path != liberty || technology_cache->tie_masters != tie_masters) {
    technology_cache = std::make_shared<const Technology>(lefs, liberty, tie_masters);
  }
  return *technology_cache;
}
}  // namespace livehd::placement
