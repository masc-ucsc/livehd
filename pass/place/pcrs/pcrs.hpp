// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hhds/graph.hpp"
#include "inou/lefdef/physical.hpp"
#include "rapidjson/fwd.h"

namespace livehd::liberty {
struct Cell_library;
namespace timing {
struct Library;
}
}  // namespace livehd::liberty

// pass.pcrs: power, clock, reset and scan-chain networks. Only reset exists so far.
//
// A reset network is one reset signal and everything it reaches through identity buffers and
// inverters. The pass rebuilds that distribution as one balanced tree per (reset root, clock
// domain): N levels of flops (N >= 0) and a fanout cap per driver, so every sink of a domain sees
// the reset exactly N cycles late and the tree is as deep as timing needs, not as deep as fanout
// would force. A tree is rebuilt from its sinks every call (the previous tree is stripped first),
// so changing a domain's depth is just a second call with another depth.
//
// Asynchronous reset pins are served the same way (the reset is registered to the clock edge), and
// the synchronous-reset logic of the same signal moves behind the tree with them. Sinks that are
// not placeable library cells (graph outputs, macros) keep their direct connection.
namespace livehd::pcrs {

// Physically usable constant sources for clocked pipeline stages in a library with only async flops.
struct Stage_tie {
  std::shared_ptr<hhds::GraphIO> io;
  std::string output;
};
using Stage_ties = std::array<Stage_tie, 2>;

// Whether the logic behind a load (`instance:pin`) limits the clock. Such a load shares its flop with few others, all of them
// urgent too, so its flop launches sooner.
using Urgent = std::function<bool(std::string_view label)>;
// New cells, and the middle of the loads each drives, in the unit of the positions.
using Centers = std::map<std::string, std::pair<double, double>, std::less<>>;

struct Options {
  unsigned fanout = 32;  // loads on any driver of the tree (>= 2)
  // Rebuild every network, also one whose domains all keep their depth: the first call that knows where the
  // cells are regroups the sinks by position (a tree built before placement follows instance names).
  bool regroup = false;
  // Wire capacitance per position unit (the unit Position_of answers in). With it and the positions, every minted
  // cell is the smallest of its family that the pins and the wire it drives leave at half its capacitance limit;
  // 0 counts the pins only.
  double wire_ff_per_unit = 0;
  std::map<std::string, std::string>* minted_owners = nullptr;
  Centers* minted_centers = nullptr;
  const Stage_ties* stage_ties = nullptr;
  std::string_view route_layers;  // synth.route.layers: minted cells need pins at or below its top (routing::Row_pin_access)
  Urgent urgent;
  const liberty::timing::Library* models = nullptr;  // borrowed for this call, for per-pin loads and output slew
};

// How deep one clock domain's tree is. `domain` names the (reset root, root clock) pair, `sinks` is
// its load count, `current` the flop levels of the tree already in the graph (absent: none yet). The
// default keeps the current depth, and starts a new domain flat when one driver can serve it, with
// one flop level otherwise. A network whose domains all keep their depth is left untouched.
using Depth_policy = std::function<unsigned(std::string_view domain, size_t sinks, std::optional<unsigned> current)>;

// Where a placed cell is, for spatial clustering (the sinks of one flop are neighbours). An empty
// result keeps instance-name order, which follows the source hierarchy.
using Position_of = std::function<std::optional<std::pair<double, double>>(std::string_view instance)>;

struct Domain_stats {
  std::string name;
  unsigned depth = 0;
  unsigned sinks = 0;
  unsigned flops = 0;
  unsigned buffers = 0;
  bool kept = false;  // already at this depth: the tree was not rebuilt
  // Full instance names of the cells serving this domain, for mapping a timing path back to its
  // domain. Flops are exact; buffers of a network with several domains are listed with its first domain.
  std::vector<std::string> cells;
  // `instance:pin` labels of the domain's flop D and Q pins, where the reset hops are timed.
  std::vector<std::string> flop_pins;
};

// A buffer or inverter that the pass kept as one sink of a tree because it cannot be taken out: the fanout behind it is whatever
// the synthesized logic gave it, and no flop level of the tree reaches it.
struct Opaque_sink {
  std::string name, reason;
  unsigned loads = 0;
};
struct Stats {
  std::vector<Opaque_sink> opaque;  // see Opaque_sink
  unsigned fanout = 0;              // the cap the trees were built with
  unsigned networks = 0;            // reset roots rebuilt
  unsigned sinks = 0;
  unsigned flops = 0;
  unsigned buffers = 0;
  unsigned removed = 0;  // cells of the previous distribution deleted
  unsigned skipped = 0;  // roots left alone (multi-bit, multi-driver or tied)
  double flop_um2 = 0;   // LEF area of the flop master (0: none placeable)
  std::vector<Domain_stats> domains;
};

// Publish the reset domains of the accepted placement, including the depth every sink sees.
void write_qor(rapidjson::Document& report, const Stats&, unsigned fanout, uint64_t present_flops);

// `depth_of` and `position_of` are optional. The graph must be the FLAT mapped netlist.
Stats build_reset(hhds::Graph& graph, const physical::Technology& tech, const liberty::Cell_library& cells, const Options& options,
                  const Depth_policy& depth_of = {}, const Position_of& position_of = {});

// Replace every flop this pass minted (node attribute pcrs_stage) by a wire, or by an inverter when the cell's Q is
// inverted, and delete it. Formal equivalence then compares the design as if the network had zero depth, which is
// what the design means whatever depth timing chose. Returns the flops bypassed. Each flop's D pin is port 1 and its
// Q pin port 3 (liberty::create_dff_io).
unsigned bypass_stages(hhds::Graph& graph);

// The depth each clock domain should have, shared by every placement call of one flow so a decision
// made in a timing round survives the next build. Unknown domains start by the default policy.
class Depth_state {
public:
  unsigned max_depth = 8;  // 0: no flop levels (synth.place.pcrs.reset_pipeline=false), a balanced buffer tree
  [[nodiscard]] std::optional<unsigned> get(std::string_view domain) const;
  void set(std::string_view domain, unsigned depth);
  // Explicit entry first, else the depth already in the graph, else the default start.
  [[nodiscard]] Depth_policy policy(unsigned fanout) const;
  [[nodiscard]] const std::map<std::string, unsigned, std::less<>>& all() const { return depth_; }
  bool clustered = false;  // the trees in the graph were grouped by cell position (see Options::regroup)

private:
  std::map<std::string, unsigned, std::less<>> depth_;
};

// Timing evidence for a depth decision: the physical labels (`instance:pin`) of the worst setup path,
// and the slack/arrival of any pin (nullopt: the pin is unknown).
struct Pin_timing {
  std::optional<double> slack, arrival;
};
using Timing_of = std::function<Pin_timing(std::string_view label)>;

// Deepen the domain whose cells are on the worst setup path: one level at least, and straight to the depth
// where no hop branches by more than `branching` (each timing round is expensive, and a reset hop is
// spread over the die, so a narrower tree is what shortens it). A reset path that is the critical path is
// what a deeper tree fixes; the worst path of the design elsewhere is not this pass's business, and TNS is
// not consulted (the clock goal may be unreachable). One domain per call. Returns the domain that grew, or empty.
std::string retarget_for_wns(const Stats& stats, const std::vector<std::string>& worst_path, Depth_state& state, unsigned branching = 8);

// Remove one flop level from every domain whose reset hops have slack to spare: its worst slack must
// exceed the longest hop arrival plus `margin` (merging two hops costs about one more hop). Meant for
// the last timing iteration, when the placement is settled. Returns the domains that shrank.
std::vector<std::string> retarget_shrink(const Stats& stats, const Timing_of& timing, double margin, Depth_state& state);

// One placement call's reset distribution, the placer's only entry into this pass. Everything it knows comes
// in as values (no placement Options): the tree cap (synth.fanout.reset_max), the flow's shared depth decisions
// (synth.place.pcrs.reset_pipeline=false caps them at 0), the placement the call starts from, and the wire
// capacitance per DBU the cells are sized for. A tree built before the first placement groups its sinks by
// instance name; the first call that starts from a placement regroups them by position, once. A call without
// GP iterations (final legalization, region refinement) cannot place a new tree, so a tree in the graph keeps
// its depth there.
struct Place_call {
  unsigned fanout = 16;
  Depth_state* depth = nullptr;
  const physical::Floorplan* seed = nullptr;
  bool no_gp = false;
  double wire_ff_per_unit = 0;
  std::map<std::string, std::string>* minted_owners = nullptr;
  Centers* minted_centers = nullptr;
  const Stage_ties* stage_ties = nullptr;
  std::string_view route_layers;  // synth.route.layers (Options::route_layers)
  Urgent urgent{};                // loads known to be urgent: every tree is grouped again
  const liberty::timing::Library* models = nullptr;
};
Stats distribute_resets(hhds::Graph& graph, const physical::Technology& tech, const liberty::Cell_library& cells, const Place_call& call);

// A cell minted by this pass, by its instance name (leaf segment after the hierarchy prefix).
std::string_view instance_leaf(std::string_view instance);
bool is_pcrs_cell(std::string_view instance);

}  // namespace livehd::pcrs
