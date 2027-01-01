// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The native technology mapper: an AND/XOR subject graph in, a cell netlist out.
//
// Both phases of every node are mapped. A phase is a library cell over a cut, or an inverter on the node's other
// phase. One delay round picks the fastest cover, area-flow rounds and exact-area rounds then recover area under
// the required times of the cover before them. Opt-in depth recovery freezes the first cover's bounds,
// verifies alternative cuts and re-times candidate covers under the same output loads.
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <span>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "cell_netlist.hpp"
#include "lnet.hpp"
#include "match_library.hpp"
#include "peephole.hpp"

namespace livehd::tmap {

// The subject graph: a structurally hashed AND/XOR graph with complemented edges.
// Literal = 2 * node + complement. Node 0 is the constant 0. Fanins precede their readers.
struct Subject {
  static constexpr uint32_t kUndriven = std::numeric_limits<uint32_t>::max();  // an output nothing drives
  enum class Kind : uint8_t { constant, source, and2, xor2 };
  struct Node {
    Kind kind = Kind::constant;
    std::array<uint32_t, 2> in{};  // fanin literals
  };
  std::vector<Node> nodes;
  std::vector<uint32_t> sources;  // source nodes in boundary order: the inputs, then the latch outputs
  std::vector<uint32_t> outputs;  // literals in boundary order: the outputs, then the latch inputs
  // Member literals equal the positive representative and precede it in
  // topological order. Members are not additional loads on the original DAG.
  absl::flat_hash_map<uint32_t, std::vector<uint32_t>> choices;
  uint32_t latches = 0;
  // False: add_xor builds three ANDs (for a library with no XOR cell in either phase).
  bool xor_nodes = true;

  Subject() { nodes.emplace_back(); }
  uint32_t add_source();
  // Constants and equal or complementary operands fold; equal gates are shared.
  uint32_t add_and(uint32_t a, uint32_t b);
  uint32_t add_xor(uint32_t a, uint32_t b);
  uint32_t add_or(uint32_t a, uint32_t b) { return add_and(a ^ 1U, b ^ 1U) ^ 1U; }
  uint32_t add_mux(uint32_t select, uint32_t when_true, uint32_t when_false);

private:
  absl::flat_hash_map<uint64_t, uint32_t> and_index_, xor_index_;
};

// The subject graph of a LUT network over the same boundary: its inputs then its latch outputs as sources, its
// outputs then its latch inputs as outputs. A LUT of one or two inputs becomes the gate it is; a wider one is
// expanded on its inputs, top down.
Subject subject_from_lnet(const synth::Lnet& net, bool xor_nodes);
// A digest of the structure of a subject graph: its nodes in order, its boundary and its outputs. The same logic
// translated the same way has the same digest, and then the same literals.
[[nodiscard]] uint64_t digest(const Subject& subject);

struct Cut {
  uint64_t truth = 0;
  std::array<uint32_t, kMaxGatePins> leaves{};
  uint16_t neg = 0;  // wide cuts only, truth holds the group sizes
  uint8_t k = 0;
};

struct Map_options {
  uint32_t cut_limit = 12;  // priority cuts kept per node, besides the node's fanin cut
  uint32_t flow_rounds = 2, exact_rounds = 2;
  // Also finish and measure the cover of the first area round: when both it and the cover of the last round meet
  // the target, the smaller of the two is the result.
  bool early_cover = true;
  // Required time of the outputs. 0: the worst arrival of the delay round. A target the delay round cannot meet
  // is relaxed to what it reached.
  double target = 0;
  // How a missed target is relaxed. false: every output by the worst miss, so the area recovery may slow each of
  // them down to the latest one. true: a late output keeps the arrival it reached and the others keep their time.
  bool own_miss = false;
  std::vector<double> arrival;        // per source; empty: 0
  std::vector<double> input_slew_ps;  // per source, then per latch output; empty: library reference slew
  std::vector<double> required;       // per output; empty: target
  std::vector<double> planned;        // the same for the cover, which works at reference loads; empty: required
  // Past this many cell readers a net is driven through a balanced tree of the library buffer. 0: no tree.
  uint32_t max_fanout = 0;
  uint32_t post_fanout = 0;            // cap used to price trees when synthesis realizes them after mapping
  bool virtual_data = false;           // assembled design selects the tree strengths and input isolation
  bool crossing_inputs = false;        // upstream region drives at least one input
  std::vector<double> output_load_ff;  // per output, for the final timing; empty: the library reference load
  // Per subject literal: the capacitance of the wire a cell that realizes the literal drives, as a placement of the
  // same logic measured it. It loads that cell in the sizing and in the final timing. Empty,
  // or 0 for a literal: no wire, the cell drives the pins it feeds alone.
  std::vector<float> wire_ff;
  // The wire of a cell with no measured literal (a tree buffer, or logic the placement saw in another structure):
  // the mean wire of the region. 0: none.
  float wire_default_ff = 0;
  // Placed roots in the failing timing window retain the arrival reached by the delay round.
  std::vector<uint32_t> critical_roots;
  std::vector<float> wire_delay_ps;  // worst measured sink delay of a literal with the same structural identity
  bool cover_wires = false;
  uint32_t depth_max = 0;
  // Optional ordinary mapping under the same library and constraints. Only
  // protected cone replacements may change it during a recovery probe.
  const Map_options* control = nullptr;
  double guard = 0.02;
  double growth = 0.01;
  std::vector<uint32_t> input_depth, downstream_depth;
  // Mean wire C (fF) and resistance (ohms) indexed by selected fanout.
  std::map<unsigned, std::pair<float, float>> wire_by_fanout;
  bool depth_protect = false;
  bool adaptive_cuts = false;
  // The wire of a cell without a measured one, in fF per square root of the area of a mean cell of the cover: its readers
  // are a few cells away. 0: none.
  float color_wire = 0;
  uint32_t wire_cost = 0;  // price of a live net in percent of minimum inverter area
  // After the cover, rewrite small cones of mapped cells across cover boundaries with one or two cells, and absorb
  // inverters into their readers or drivers, when area drops and timing allows (peephole.hpp).
  bool peephole = false;
  // Size the gates of the cover against the same target, arrivals and loads (sizer.hpp). Timed libraries only.
  bool size = false;
  std::function<bool()> admit;  // polled between nodes; false abandons the mapping
  // Optional caller-owned cut policy. The first cut is always the fanin
  // pair. The chosen frontier is reused for all area rounds.
  std::function<void(uint32_t, std::vector<Cut>&)> select_cuts;
};

// The same boundary order at every step, including D inputs. Measurements use actual
// pin loads, before buffering and sizing, so it is possible to isolate recovery losses.
struct Delay_parts {
  double launch = 0, logic = 0, wire = 0, buffer = 0;
};
struct Cover_stage {
  std::vector<double> arrival;
  std::vector<uint32_t> depth;
  std::vector<Delay_parts> parts;
  bool rejected = false;
};

struct Map_stats {
  Cover_stage fastest, recovered, rewritten;
  uint32_t restored_outputs = 0;
  uint64_t cuts = 0;
  uint64_t exact_steps = 0;  // cells that the exact area rounds took in or out of the cover to price candidates
  bool early_cover = false;  // the cover of the first area round was kept (Map_options::early_cover)
  uint32_t gates = 0, inverters = 0, buffers = 0, depth = 0;
  uint32_t upsized = 0, downsized = 0, swapped = 0;  // sizing moves
  uint32_t wired = 0;                                // cells loaded with a recorded wire, not with color_wire
  Peephole_stats peephole;                           // Map_options::peephole
  double area = 0;
  // Worst arrival of the mapped netlist under its own loads (ps), or its cell depth for an untimed library.
  double delay = 0;
  int worst_output = -1;
  // Over the outputs later than their own required time or the target: the worst miss and the mean one.
  double miss = 0, mean_miss = 0;
  std::vector<double> planned, arrival;  // time of each output in the cover, at reference loads, and in the netlist
};

struct Map_result {
  static constexpr uint32_t kNoRoot = std::numeric_limits<uint32_t>::max();
  bool ok = false, refused = false;  // refused: `admit` said no
  std::string reason;
  synth::Cell_netlist netlist;  // sources: the inputs then the latch outputs, as Kind::source and Kind::latch
  // The cover, in cell order: the subject literal (2 * node + complement) each cell of `netlist` realizes; kNoRoot
  // for a constant and for a buffer of a fanout tree. With the digest of the subject graph it names a mapped root
  // from one run to the next.
  std::vector<uint32_t> roots;
  Map_stats stats;
};

Map_result map(const Subject& subject, const Match_library& library, const Map_options& options);

struct Netlist_timing {
  std::vector<uint32_t> output_depth;
  double delay = 0;
  int worst_output = -1;
  uint32_t depth = 0;
  std::vector<double> arrival;  // per output, then per latch input
};
// Arrival times of a mapped netlist with every cell's load taken from the pins it drives. `arrival` is per source
// then per latch output (empty: 0), `output_load_ff` per output then per latch input (empty: the reference load),
// `wire_ff` per cell the wire its output drives besides (empty: none). `relieved`: each net with the buffer behind its driver
// that helps most, when one does. Design sizing does as much for a net with many readers and nothing for a long chain, so two
// structures compare this way and not at the loads of the mapping. With `choose_trees` the virtual fanout is a
// ceiling. Time the direct connection, a single buffer and balanced trees at the selected load of each gate.
Netlist_timing time_netlist(const synth::Cell_netlist& netlist, const Match_library& library, std::span<const double> arrival,
                            std::span<const double> output_load_ff, std::span<const double> input_slew_ps = {}, std::span<const double> wire_ff = {},
                            std::span<const double> wire_delay_ps = {}, uint32_t virtual_fanout = 0, std::span<const uint32_t> input_depth = {},
                            std::vector<Delay_parts>* parts = nullptr, bool relieved = false, bool choose_trees = false);

}  // namespace livehd::tmap
