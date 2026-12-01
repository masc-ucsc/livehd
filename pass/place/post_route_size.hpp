// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
// Post-route in-place sizing on routed RC (todo/livehd/3p-pnrflow.html, B9, first version).
//
// After the route and its extraction, the drivers that break max transition or max capacitance on the routed RC, and
// the drivers of the worst setup paths, get a larger cell of the same function that fits where the old one sits (the
// same width, or the free sites to its right in its row): no cell moves, no new cell. Only the nets on the resized
// cells (and any net whose metal lies inside a grown footprint) lose their wires and are routed again, every other net
// keeps its metal. The batch is re-extracted and re-timed and kept only when no net is left unrouted that was not
// before, the router reports no new finding, setup improves (WNS, else TNS) and the electrical violations do not grow;
// otherwise netlist, floorplan and RC go back together. A fixed number of rounds; no timeout.
#include <array>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "place.hpp"
#include "technology_rc.hpp"

namespace livehd::placement {
// One finding of the router's whole-design verify: kind, nets (space separated, "fixed" for cell or special metal), box.
struct Verify_record {
  std::string kind, nets;
  int64_t     xl = 0, yl = 0, xh = 0, yh = 0;
};
struct Route_check {
  std::vector<Verify_record> findings;
};
struct Post_route_size_io {
  // Route the nets listed one per line in `only` (their wires already stripped in `fp`; an empty list routes nothing),
  // every other net keeping its metal and every cell its site; write `out_def`; verify the WHOLE written design and
  // return every finding (an unrouted net is a "no-wires" finding).
  std::function<Route_check(const physical::Floorplan& fp, const std::string& only, const std::string& out_def)> route;
  Route_technology_rc model;
  std::string         dir;            // where the round files go
  unsigned            rounds    = 2;  // route calls at most
  size_t              max_setup = 200;  // setup-path drivers per round, worst slack first
  size_t              max_cells = 100;  // cells per round, by gain per touched net
};
struct Post_route_size_result {
  bool                changed = false;
  std::string         report;  // JSON
  std::string         routed_def;  // the accepted routed DEF (empty when nothing was kept)
  physical::Floorplan routed;
  Timing_feedback     timing;
};
// `placed` holds the routed RC (its parasitics) and `routed` the routed floorplan; `before` is the timing on them and
// `baseline` the router's verify findings of that route.
Post_route_size_result post_route_size(Result& placed, const Options& options, const Evaluate& evaluate, physical::Floorplan routed,
                                       const std::vector<Verify_record>& baseline, const Timing_feedback& before,
                                       const Post_route_size_io& io);
// Pin swap (todo/livehd/3p-pnrflow.html 2.6, synth.route.pin_swap). The input pairs (master, pin, pin) of every
// combinational cell of the inventory whose function does not change when the two inputs trade values: the Liberty
// function is evaluated with the two inputs exchanged and the truth tables compared, over every input assignment.
std::vector<std::array<std::string, 3>> equivalent_input_pairs(const Options& options);
// Apply router pin swaps (instance, pin_a, pin_b) in order to the placed netlist (graph edges), its floorplan
// connections and its RC labels. Each swap is checked again before it is committed: the instance's master must have
// the two inputs equivalent by the truth-table check above (the cone of a swap is that one cell, every other cell
// keeps its inputs, so this is an exact local equivalence check), and both pins must be scalar with one driver.
// Throws on a swap that does not check (the routed DEF and the netlist would disagree). Returns the swaps applied.
size_t apply_pin_swaps(Result& placed, const Options& options, const std::vector<std::array<std::string, 3>>& swaps);
}  // namespace livehd::placement
