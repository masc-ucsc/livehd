// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <filesystem>
#include <map>

#include "backedit.hpp"

namespace livehd::bsyn {

// Compare the previous published graph with a fresh, verified replay. This
// summary only selects the search budget. It never authorizes an edit.
struct Replay_timing {
  uint64_t constraints = 0, coverage = 0, path = 0;
  float worst = 0;
  // Worst setup slack of each color (region definition) with a timed path.
  // It never selects a budget. It only reopens an unchanged color for search.
  std::map<std::string, float, std::less<>> regions;
  static Replay_timing capture(Timer& timer, const Score& score);
  static std::map<std::string, float, std::less<>> region_slack(Timer& timer);
  std::string_view compare(const Replay_timing& now) const;
};

// A cache stores Boolean edits in dependency order. Timing is re-evaluated
// against both the current boundary and the initial design on every reuse.
// The row of an edit in the journal. Without `sizes` the cells it replaces are only named: their sizes follow the design.
std::string describe(const Edit& edit, const tmap::Match_library& cells, bool sizes = true);

class Cache {
public:
  Cache(const Options& options, std::string_view top, const synth::Backsynth_seeds& seeds, std::string_view liberty, bool predict_clock = false);
  std::vector<Edit> load(const tmap::Match_library& cells, const std::vector<tmap::Paired_cell>& pairs, Replay_timing& previous) const;
  void save(const tmap::Match_library& cells, std::span<const Edit> edits, const Replay_timing& published, Stats& stats) const;
  // Where the finished netlists of these options go, and what they depend on besides the options.
  std::filesystem::path netlists() const;
  std::string key(const timing::fast::Report_inputs& inputs) const;
  void save_regions(const std::map<std::string, float, std::less<>>& regions) const;
  std::map<std::string, float, std::less<>> load_regions() const;

private:
  std::filesystem::path file;
  std::string identity;
};
}  // namespace livehd::bsyn
