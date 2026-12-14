// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <filesystem>

#include "backedit.hpp"

namespace livehd::bsyn {

// A cache stores Boolean edits in dependency order. Timing is re-evaluated
// against both the current boundary and the initial design on every reuse.
class Cache {
public:
  Cache(const Options& options, std::string_view top, const synth::Backsynth_seeds& seeds, std::string_view liberty);
  std::vector<Edit> load(const tmap::Match_library& cells, const std::vector<tmap::Paired_cell>& pairs) const;
  void save(const tmap::Match_library& cells, std::span<const Edit> edits, Stats& stats) const;

private:
  std::filesystem::path file;
  std::string identity;
};
}  // namespace livehd::bsyn
