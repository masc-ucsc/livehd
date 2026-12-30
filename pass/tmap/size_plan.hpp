// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "design_fanout.hpp"
#include "design_sizer.hpp"
#include "pass/timing/bind_graph.hpp"

namespace livehd::tmap {

// A group is a definition cell, including all its occurrences. These indices
// belong to the current binding only. On disk use the module signature and
// the cell's ordinal within that module.
struct Rewire {
  uint32_t group = 0;
  uint8_t i = 0, j = 0, levels = 0;
};
inline constexpr uint8_t kDissolve = 255;

// Shares of the slowest path, so that they mean the same on every design and technology: a smaller gain is no improvement, float
// sums in another order stay within a tie, and edits that are kept or dropped together may cost this loss somewhere.
struct Least_change {
  explicit Least_change(const timing::fast::Engine& engine) : Least_change(engine.longest_path_ps()) {}
  explicit Least_change(float longest_path_ps) : gain_ps(kLeastGain * longest_path_ps), tie_ps(2e-6f * longest_path_ps), loss_ps(1e-3f * longest_path_ps) {}
  float gain_ps, tie_ps, loss_ps;
};

// A clock misses setup by more than before. Edits for speed may use the slack of a clock that has some to spare, and one clock must
// not fail for another. A fresh wire estimate can differ from the incremental one, so a small share of its path is no loss.
bool fails_more(const timing::fast::Clock_report& after, const timing::fast::Clock_report& before);

// Engine::setup_window, and a window for the clocks whose early and late arrivals differ. The timer has no exact slack per launch and
// capture for these. The slack of an endpoint is right all the same and is compared with that of the others with the same capture
// clock and budget. `by_endpoint` is set then.
std::optional<timing::fast::Engine::Setup_window> endpoint_window(const timing::fast::Engine& engine, double window_percent, bool& by_endpoint);

class Size_plan {
public:
  using Groups = std::vector<std::vector<uint32_t>>;
  Size_plan(const timing::fast::Bound_graph& bound, const Groups& groups, const timing::fast::Wire_model& wire, const timing::fast::Report_inputs& in,
            const Design_size_options& options, bool replay);
  void save(const std::vector<Rewire>& edits, const Groups& groups, const std::vector<uint32_t>& original, const timing::fast::Netlist& netlist) const;
  // The design refused the edits of the record. Drop the copies that brought them, or each later mapping replays them for nothing.
  void discard() const;
  bool active(uint32_t group) const { return search.empty() || search[group]; }
  // A recorded operation of this group does not fit the design as it is now: search the group and those on its nets.
  void reopen(const timing::fast::Netlist& netlist, const std::vector<uint32_t>& cells);

  std::vector<Rewire> connections;
  std::vector<std::pair<uint32_t, std::string>> sizes;
  size_t reused = 0, boundary = 0;  // groups of the modules found in the record, and those of them to search all the same
  size_t settled = 0;               // groups of cells that the caller has finished

private:
  std::string path;
  std::string* saved_plan = nullptr;
  bool from_path = false;  // the replay uses the record of `path`, not that of another mapping
  uint64_t policy = 0;
  std::vector<bool> search;
  std::vector<uint32_t> owner;  // the group of each cell
  std::vector<uint64_t> crossing;
  std::vector<std::pair<uint64_t, uint32_t>> keys;
  std::map<uint64_t, std::vector<uint32_t>> modules;
};
}  // namespace livehd::tmap
