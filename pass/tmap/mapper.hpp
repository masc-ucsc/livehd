// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

// The native technology mapper (todo 2t-tmap, step 1): an AND/XOR subject graph in, a cell netlist out.
//
// Both phases of every node are mapped. A phase is a library cell over a cut, or an inverter on the node's other
// phase. One delay round picks the fastest cover, area-flow rounds and exact-area rounds then recover area under
// the required times of the cover before them. No trial networks: one forward pass per round.
#include <array>
#include <cstdint>
#include <functional>
#include <limits>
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

struct Map_options {
  uint32_t cut_limit = 12;  // priority cuts kept per node, besides the node's fanin cut
  uint32_t flow_rounds = 2, exact_rounds = 2;
  // Required time of the outputs. 0: the worst arrival of the delay round. A target the delay round cannot meet
  // is relaxed to what it reached.
  double target = 0;
  std::vector<double> arrival;        // per source; empty: 0
  std::vector<double> input_slew_ps;  // per source, then per latch output; empty: library reference slew
  std::vector<double> required;       // per output; empty: target
  // Past this many cell readers a net is driven through a balanced tree of the library buffer. 0: no tree.
  uint32_t max_fanout = 0;
  std::vector<double> output_load_ff;  // per output, for the final timing; empty: the library reference load
  // Per subject literal: the capacitance of the wire a cell that realizes the literal drives, as a placement of the
  // same logic measured it (todo 2t-tmap, step 5). It loads that cell in the sizing and in the final timing. Empty,
  // or 0 for a literal: no wire, the cell drives the pins it feeds alone.
  std::vector<float> wire_ff;
  // The wire of a cell with no measured literal (a tree buffer, or logic the placement saw in another structure):
  // the mean wire of the region. 0: none.
  float wire_default_ff = 0;
  // Placed roots in the failing timing window retain the arrival reached by the delay round.
  std::vector<uint32_t> critical_roots;
  std::vector<float> wire_delay_ps;  // worst measured sink delay of a literal with the same structural identity
  bool cover_wires = false;
  // Fanout-aware area recovery: past this many readers a literal needs a buffer per (cap - 1) more readers, and the
  // exact-area rounds charge the area of those buffers to the cover choice that adds the readers. 0: no charge.
  uint32_t fanout_cost = 0;
  // After the cover, rewrite small cones of mapped cells across cover boundaries with one or two cells, and absorb
  // inverters into their readers or drivers, when area drops and timing allows (peephole.hpp).
  bool peephole = false;
  // Size the gates of the cover against the same target, arrivals and loads (sizer.hpp). Timed libraries only.
  bool size = false;
  std::function<bool()> admit;  // polled between nodes; false abandons the mapping
};

struct Map_stats {
  uint64_t cuts = 0;
  uint32_t gates = 0, inverters = 0, buffers = 0, depth = 0;
  uint32_t upsized = 0, downsized = 0, swapped = 0;  // sizing moves
  uint32_t wired = 0;                                // cells loaded with a recorded wire (Map_options::wire_ff, wire_default_ff)
  Peephole_stats peephole;                           // Map_options::peephole
  double area = 0;
  // Worst arrival of the mapped netlist under its own loads (ps), or its cell depth for an untimed library.
  double delay = 0;
  int worst_output = -1;
};

struct Map_result {
  static constexpr uint32_t kNoRoot = std::numeric_limits<uint32_t>::max();
  bool ok = false, refused = false;  // refused: `admit` said no
  std::string reason;
  synth::Cell_netlist netlist;  // sources: the inputs then the latch outputs, as Kind::source and Kind::latch
  // The cover, in cell order: the subject literal (2 * node + complement) each cell of `netlist` realizes; kNoRoot
  // for a constant and for a buffer of a fanout tree. With the digest of the subject graph it names a mapped root
  // from one run to the next (todo 2t-tmap, step 5).
  std::vector<uint32_t> roots;
  Map_stats stats;
};

Map_result map(const Subject& subject, const Match_library& library, const Map_options& options);

struct Netlist_timing {
  double delay = 0;
  int worst_output = -1;
  uint32_t depth = 0;
  std::vector<double> arrival;  // per output, then per latch input
};
// Arrival times of a mapped netlist with every cell's load taken from the pins it drives. `arrival` is per source
// then per latch output (empty: 0), `output_load_ff` per output then per latch input (empty: the reference load),
// `wire_ff` per cell the wire its output drives besides (empty: none).
Netlist_timing time_netlist(const synth::Cell_netlist& netlist, const Match_library& library, std::span<const double> arrival,
                            std::span<const double> output_load_ff, std::span<const double> input_slew_ps = {}, std::span<const double> wire_ff = {});

}  // namespace livehd::tmap
