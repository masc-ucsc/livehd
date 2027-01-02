// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "semdiff.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bus_name.hpp"
#include "cell.hpp"
#include "hash_util.hpp"
#include "hhds/hash_mix.hpp"
#include "hhds/node_hash.hpp"
#include "node_util.hpp"
#include "register_replica.hpp"
#include "state_reach.hpp"

namespace livehd::semdiff {

namespace gu = livehd::graph_util;

namespace {

using hash_util::fnv1a64;
using hash_util::mix64;

constexpr uint64_t hcombine(uint64_t hash, uint64_t value) { return hash_util::combine64(hash, value); }
constexpr uint64_t hstr(std::string_view text) { return fnv1a64(text); }

// --- Pin-centric in-walk -----------------------------------------------------
//
// ONE DRIVER PER SINK PIN (graph/cell.hpp), so the SINK PIN *is* the operand and
// `inp_sorted_pins()` replaces the node-level in-edge walk: it steps the node's
// own pin list -- already sorted by ascending port_id -- and skips a driver-only
// pin by a BIT TEST, where the edge walk decoded every OUT-edge of every pin and
// threw it away.
//
// No walk in this file reads inp_edges() any more -- class or hierarchical.
// Two readers are load-bearing in its place, and neither has a substitute:
//
//   * the SORTED one. inp_sorted_pins() yields the NODE-AS-PIN (port 0) first
//     and then ascending port order, which is exactly what the edge walk saw.
//     The raw inp_pins() is NOT the same list: hhds stores port 0 as the node
//     itself, so it omits the pin a banked cell's FIRST operand sits on, and it
//     is unordered besides. Using it would silently fold two different
//     functions alike.
//   * the PLURAL one. A COMPACT LOOP Sub's carry-in sink deliberately carries
//     TWO drivers: the seed, and a self edge from its own carry-out meaning
//     "the previous ordinal" (pass/legalize.cpp:299 documents it as the single
//     sanctioned exception to one-driver-per-sink-pin). get_driver_pin() keeps
//     only ONE of them -- and its assert compiles out under NDEBUG -- which
//     here would drop half a loop's carry out of a signature and let two
//     different compact loops fold alike: a false "identical", which is the
//     failure mode semdiff exists not to have.
//
// So arbitrary-node walks route through this helper, which takes the plural
// reader on exactly the shape that needs it; a walk whose node type is already
// pinned down (a Get_mask, a Sum, the body's output node) calls
// inp_sorted_pins() directly.
//
// `fn(sink, driver)` returns false to stop the walk early; the helper returns
// false iff it stopped that way. semdiff never mutates a graph (it reports, it
// never merges), so the LAZY iterator is always the right one here and no site
// in this file needs inp_pins_snapshot().
template <typename Fn>
bool for_each_inp_operand(const hhds::Node_class& node, Fn&& fn) {
  if (node.is_loop_subnode()) {
    // The sanctioned two-driver sink: take the PLURAL reader so the seed and
    // the previous-ordinal self edge both reach `fn`.
    for (auto sink : node.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        if (!fn(sink, drv)) {
          return false;
        }
      }
    }
    return true;
  }
  for (const auto& sink : node.inp_sorted_pins()) {
    if (!fn(sink, sink.get_driver_pin())) {
      return false;
    }
  }
  return true;
}

// State cells are cut points (their data input is not followed): structure does
// not flow through them unless matching_names seeds them by hierarchical name.
bool is_state(Ntype_op op) { return op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch || op == Ntype_op::Memory; }

// A Sub whose body holds state is a cut point TOO. hhds owns bit 0 of the stored
// node type as its own is_loop_break flag (LiveHD writes `(op << 1) | loop_last`;
// see graph/node_util.hpp set_type_op / type_op_of, and the loop_last BAND in
// graph/cell.hpp) and HOISTS every loop_break node to
// a topological SOURCE — emitted before its drivers, exactly like a Flop
// (hhds/graph.cpp:2451-2453 "cut point: no ordering edges lead INTO it"). A Flop
// survives that only because we PRE-SEED its fsig/bsig, which makes the emission
// order irrelevant; an unseeded Sub instead fails the readiness check and starves
// its whole fanout cone. Sub instances only carry the bit when their body has
// state, so `is_loop_break()` is exactly the right question — and it is the SAME
// bit hhds used to order the graph, so the two can never disagree (a stale
// not-loop_break Sub is not hoisted, gets a normal structural fsig, and needs no
// seed). IO is NOT here: it is two singleton nodes below kFirstUserNodeIdx that
// forward_class never emits, and its pins already resolve by name.
// An unnamed, non-loop_break instance (an extracted ware/arith module): it has
// no instance identity to anchor a cut key on. Its hier-name fallback is the
// DEF name, so two instances of one def in a region shared one cut key and
// their obligations collided (cut_unknown on an unchanged region). It is signed
// structurally instead -- def + interface + operands, like any comb node.
bool is_anonymous_sub(const hhds::Node_class& node) { return gu::type_op_of(node) == Ntype_op::Sub && node.get_name().empty() && !node.is_loop_break(); }

bool is_cut(const hhds::Node_class& node, bool blackbox_subs = false) {
  auto op = gu::type_op_of(node);  // set_subnode rewrites only bit 0, so the op survives it
  // blackbox_subs (incremental region reuse): EVERY NAMED Sub is a cut point,
  // not just loop_break ones -- its inputs are still folded here (input rewiring
  // is caught) but its outputs are seeded sources, so a comb loop through a
  // submodule breaks and the compare keys on the Sub's IO wiring, not its
  // (separately-cached) body. An anonymous Sub is not (is_anonymous_sub).
  return is_persistent_state(node) || (op == Ntype_op::Sub && ((blackbox_subs && !is_anonymous_sub(node)) || node.is_loop_break()));
}

// Name-normalization mirror of pass/lec/encode.cpp's flop_state_key (kept local
// so pass/semdiff stays free of the cvc5-heavy pass/lec dep): strip the SSA /
// hierarchical decoration so the same RTL register matches across front-ends.
std::string normalize_reg_name(std::string_view raw) {
  std::string_view s = raw;
  // Slang transports an escaped Verilog identifier as a backtick-delimited
  // LGraph name (`bank.x`). Pyrope already carries the canonical `bank.x`.
  // The delimiters are reader syntax, not part of the RTL state identity.
  if (s.size() >= 2 && s.front() == '`' && s.back() == '`') {
    s.remove_prefix(1);
    s.remove_suffix(1);
  }
  auto name = gu::logical_hier_name(livehd::state_match::undecorated_name(s));
  // cgen's reversible memory wrapper (`<inst>.data`, or an inline `_data`
  // register) names the SAME state as its source Memory. Decoding it is what
  // lets a golden `mem` pair memory-to-memory with the round trip's
  // `__lhdmem_h6d656d_e.data`, by name, the way LEC's own correspondence does.
  if (auto key = livehd::state_match::memory_storage_key(name)) {
    return *key;
  }
  // The same storage register split into bits by synthesis: the wrapper's array `..._e.data[i][b]` (entry i, bit b;
  // `.data[i]` a whole entry) or the inline packed bus `..._e_data[k]` (k = i * bits + b, flattened; the memory's
  // width is needed to split k, so it is spelled `._flat[k]` and the memory-bank correspondence splits it).
  {
    std::string_view base = name;
    std::vector<std::string_view> indices;
    while (base.size() > 2 && base.back() == ']') {
      const auto open = base.rfind('[');
      if (open == std::string_view::npos || open + 2 > base.size() - 1) {
        break;
      }
      const auto digits = base.substr(open + 1, base.size() - open - 2);
      if (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos) {
        break;
      }
      indices.insert(indices.begin(), digits);
      base = base.substr(0, open);
    }
    if (!indices.empty() && indices.size() <= 2) {
      if (auto key = livehd::state_match::memory_storage_key(base)) {
        const auto& out = *key;
        if (indices.size() == 2) {
          return std::format("{}._mem[{}][{}]", out, indices[0], indices[1]);
        }
        return base.ends_with(".data") ? std::format("{}._mem[{}]", out, indices[0]) : std::format("{}._flat[{}]", out, indices[0]);
      }
    }
  }
  // The storage cells of a memory lowered to registers sit BELOW the same wrapper (`__lhdmem_h<hex>_e._mem[i][b]`):
  // spelled with the source name they are `<mem>._mem[i][b]`, the bank the memory-bank correspondence looks for.
  if (auto below = livehd::bus_name::decode_memory_instance(name)) {
    if (below->find("._mem[") != std::string::npos) {
      return *below;
    }
  }
  return name;
}

// The state an integrated clock-gate cell realizes is the source latch it replaced: `<latch>__icg[<k>]`, with the cell
// model's own state segment after it (`.IQ`), keys as `<latch>`. A gate synthesis inserted on its own keys after its
// gate name, which nothing on the source side shares.
std::string clock_gate_source(std::string nm) {
  const auto at = nm.rfind("__icg");
  if (at == std::string::npos || at == 0) {
    return nm;
  }
  size_t end = at + 5;
  while (end < nm.size() && std::isdigit(static_cast<unsigned char>(nm[end]))) {
    ++end;
  }
  if (end != nm.size() && nm[end] != '.') {
    return nm;
  }
  nm.resize(at);
  return nm;
}

// A clock gate synthesis inserted: `<gate>__icg[<k>]`, an integrated cell (region_writer), or `<register>_clkgate`, the
// latch of a gate whose AND was mapped in another region (design_prepare). A cell model may add its own state segment
// after either (`.IQ`). A source may name its own latch `<x>_clkgate`, so only the implementation's are inserted ones.
bool is_inserted_clock_gate(std::string_view name, Ntype_op op, bool impl) {
  const auto closes = [&name](size_t end) { return end == name.size() || name[end] == '.'; };
  if (const auto at = name.rfind("__icg"); at != std::string_view::npos) {
    size_t end = at + 5;
    while (end < name.size() && std::isdigit(static_cast<unsigned char>(name[end]))) {
      ++end;
    }
    return closes(end);
  }
  constexpr std::string_view latch = "_clkgate";
  const auto at = name.rfind(latch);
  return impl && op == Ntype_op::Latch && at != std::string_view::npos && at != 0 && closes(at + latch.size());
}

std::string state_key(hhds::Graph* g, const hhds::Node_class& node) {
  if (auto origin = node.attr(livehd::attrs::aggregate_origin); origin.has() && !origin.get().empty()) {
    return "n:" + normalize_reg_name(origin.get());
  }
  auto pn = gu::pin_name_of(node.get_driver_pin(0));
  if (pn.empty()) {
    pn = gu::node_name_of(node);
  }
  std::string gate_source;  // owns the shortened name pn may point at
  if (gu::type_op_of(node) == Ntype_op::Latch) {
    gate_source = clock_gate_source(std::string(pn));
    pn = gate_source;
  }
  if (auto nm = normalize_reg_name(pn); !nm.empty()) {
    return "n:" + nm;
  }
  auto ref = node.attr(hhds::attrs::srcid);
  if (ref.has()) {
    auto span = g->source_locator().resolve_span(ref.get());
    if (!span.file.empty()) {
      return std::format("s:{}-{}@{}", span.start_byte.value_or(0), span.end_byte.value_or(0), span.file);
    }
  }
  return "f:" + std::to_string(static_cast<uint64_t>(node.get_debug_nid()));
}

// The cross-side identity of a cut point. A cut Sub is keyed by its INSTANCE
// hierarchical name (node_kind_key already folds the def gid, so the def identity
// is covered separately); a state cell keeps its existing state_key. The
// instance keeps its OWN name even when it is a transparent `__flat___` wrapper
// (normalize_reg_name drops only transparent ancestors): dropping it would give
// every transparent sibling the same key, and a cut key is a per-node identity.
std::string cut_point_key(hhds::Graph* g, const hhds::Node_class& node) {
  if (gu::type_op_of(node) == Ntype_op::Sub) {
    return "u:" + normalize_reg_name(node.get_hier_name());
  }
  return state_key(g, node);
}

// Width of a node's first sized driver pin (0 = unknown). Folded into the key so
// differing literal widths never falsely match.
int32_t node_out_bits(const hhds::Node_class& node) {
  // Driver pins, not out-edges: this only ever reads `e.driver`, and out_edges()
  // repeats a driver once per sink (a clock pin repeats it 100K+ times).
  // out_sorted_pins() yields each CONNECTED driver pin exactly once, in
  // ascending port order -- same first-sized-pin answer, no fanout scan.
  for (const auto& drv : node.out_sorted_pins()) {
    if (auto b = gu::bits_of(drv); b != 0) {
      return b;
    }
  }
  return 0;
}

// A Sub's INTERFACE identity: def name + every port's name/width/sign, folded
// order-independently (XOR over the decls). Round-trip stable -- keyed on names,
// never on port_id/get_subnode_gid (both are node-id-like handles the abc cache
// round-trip reassigns; see seed_cut_subs). 0 for a non-Sub or a Sub with no
// resolvable IO. Used by the traversal verify to enforce the blackbox contract:
// a child-body edit leaves this unchanged, a child-interface change breaks it.
uint64_t sub_iface_key(const hhds::Node_class& node) {
  if (gu::type_op_of(node) != Ntype_op::Sub) {
    return 0;
  }
  auto io = node.get_subnode_io();
  if (!io) {
    return 0;
  }
  uint64_t h = hcombine(hstr("\x01subif"), hstr(io->get_name()));
  uint64_t acc = 0;
  auto fold = [&](const auto& decls, uint64_t tag) {
    for (const auto& p : decls) {
      uint64_t ph = hcombine(tag, hstr(p.name));
      ph = hcombine(ph, static_cast<uint64_t>(p.bits));
      ph = hcombine(ph, p.unsign ? 1ULL : 2ULL);
      acc ^= ph;
    }
  };
  fold(io->get_input_pin_decls(), hstr("\x01i"));
  fold(io->get_output_pin_decls(), hstr("\x01o"));
  return hcombine(h, acc);
}

// Cross-design identity of a native compact-loop descriptor. Port ids are
// allocation-local, so resolve every role/carry endpoint through the callee IO
// and fold names plus declared shape. This participates in BOTH structural
// identity and canonical_digest through node_kind_key: a descriptor-only edit
// must never hit the no-solver semdiff shortcut or a warm verdict-cache entry.
uint64_t loop_descriptor_key(const hhds::Node_class& node) {
  auto loop = node.subnode_loop();
  auto io = node.get_subnode_io();
  if (!loop || !io) {
    return 0;
  }

  auto port_key = [&](hhds::Port_id pid, bool input) {
    const auto& decls = input ? io->get_input_pin_decls() : io->get_output_pin_decls();
    for (const auto& p : decls) {
      if (p.port_id != pid) {
        continue;
      }
      uint64_t h = hcombine(hstr(input ? "\x01li" : "\x01lo"), hstr(p.name));
      h = hcombine(h, static_cast<uint64_t>(p.bits));
      return hcombine(h, p.unsign ? 1ULL : 2ULL);
    }
    // Malformed descriptors are rejected by HHDS validation / occurrence
    // materialization. Keep the structural key fail-closed meanwhile: an
    // unresolved pid is side-local and therefore cannot match by coincidence.
    const std::string_view bad_tag = input ? std::string_view{"\x01" "bad-li"} : std::string_view{"\x01" "bad-lo"};
    return hcombine(hstr(bad_tag), static_cast<uint64_t>(pid));
  };

  uint64_t h = hstr("\x01subnode-loop-v1");
  h = hcombine(h, static_cast<uint64_t>(loop->first));
  h = hcombine(h, static_cast<uint64_t>(loop->step));
  h = hcombine(h, loop->count);
  h = hcombine(h, loop->index_input ? port_key(*loop->index_input, true) : hstr("\x01no-index"));
  h = hcombine(h, loop->activation_input ? port_key(*loop->activation_input, true) : hstr("\x01no-active"));
  h = hcombine(h, loop->next_active_output ? port_key(*loop->next_active_output, false) : hstr("\x01no-next-active"));

  // The carries are a MULTISET of (input port, output port) pairs; order is
  // the group's storage order, not a contract.
  hhds::Field_combiner carries;
  for (const auto& c : node.subnode_group().carries()) {
    carries.add(hcombine(port_key(c.input_port(), true), port_key(c.output_port(), false)));
  }
  return hcombine(h, carries.value());
}

// op + width + subnode identity: the local "kind" part of a node's key, shared
// by the forward and backward signatures (a Sub also folds in its def gid so two
// instances of different modules never match).
uint64_t node_kind_key(const hhds::Node_class& node) {
  uint64_t h = hcombine(0x5e3d1ff0ULL, static_cast<uint64_t>(gu::type_op_of(node)));
  h = hcombine(h, static_cast<uint64_t>(static_cast<uint32_t>(node_out_bits(node))));
  if (auto gid = node.get_subnode_gid(); gid != hhds::Gid_invalid) {
    h = hcombine(h, static_cast<uint64_t>(gid));
  }
  if (node.is_loop_subnode()) {
    h = hcombine(h, loop_descriptor_key(node));
  }
  // An asynchronous memory reset is an attribute, not a pin as on a flop: it acts without a clock edge.
  if (gu::type_op_of(node) == Ntype_op::Memory) {
    if (const auto async = node.attr(livehd::attrs::memory_async_reset); async.has() && async.get() != 0) {
      h = hcombine(h, hstr("\x01masync"));
    }
  }
  return h;
}

// Fold a port-grouped operand list into a signature: commutative-normalize
// WITHIN each sink-port class but never across ports — so Sum's added (port A)
// and subtracted (port B) operands stay distinct while `a+b == b+a`.
//
// hhds::group_fold is THE shared spelling of this composition (hhds/node_hash.hpp)
// -- the same rule canonical_node_hash applies to a node's own operands. It folds
// each bank with a Field_combiner and then combines the bank digests POSITIONALLY
// in ascending role order, which is stronger than the flat "mix the role into
// each term" fold it replaced: no term can migrate across roles even under a
// collision in the role mixing.
//
// BANK, not raw pid: a commutative cell now spends one pid per OPERAND
// (graph/cell.hpp's ONE DRIVER PER SINK PIN block), so keying on the raw pid
// would make `a+b` and `b+a` two DIFFERENT signatures and every structural
// match across an operand reordering would fail. Ntype::sink_bank folds those
// consecutive pids back to the role and is the identity everywhere else.
uint64_t fold_operands(uint64_t base, absl::flat_hash_map<int, std::vector<uint64_t>>& by_port) { return hhds::group_fold(base, by_port); }

// ---- tier-2 state pairing (full-match, the simplified SynAlign scheme) ------
// Pair the state cells tier-1 name matching left unmatched, by structural
// signature: a cell pairs when the RESOLVED POINTS in its transitive fan-in
// (SRP) and fan-out (ERP) — graph IOs + already-paired state cells, walked over
// the sequential (state-to-state through comb) graph — are EXACTLY equal on
// both sides and the signature is unambiguous (one candidate per side). Newly
// paired cells become resolved points themselves; iterate to a fixed point.
// Full-match only, ambiguity-conservative: no half/partial relaxation — the
// paper's full matches were the 100%-precise tier, and lec re-verifies anyway.
// Clock/reset/comptime pins are excluded (globally shared, no discriminating
// information); init values fold into the signature (the LEC pair
// precondition: never pair state whose reset values differ).

// The sink ports of a state cell that carry DATA (traced by the sequential
// walk). Everything else — clock, reset, polarity, pipe bounds — is excluded.
bool data_sink_port(Ntype_op op, int pid) {
  switch (op) {
    case Ntype_op::Flop  :
    case Ntype_op::Latch : return pid == 3 || pid == 4;                          // din, enable
    case Ntype_op::Fflop : return pid == 0 || pid == 3 || pid == 5 || pid == 6;  // valid, din, flush, stop
    case Ntype_op::Memory: {
      // Port k's pins sit at k*Memory_port_stride + role (graph/cell.hpp), so
      // test the role: a raw pid would drop every port but the first.
      const auto role = pid % Ntype::Memory_port_stride;
      return role == 0 || role == 3 || role == 4 || role == 12 || role == 13;  // addr, din, enable, update, update_enable
    }
    default: return true;  // comb node: every input is data
  }
}

struct State_cell {
  hhds::Node_class node;
  std::string key;            // state_key (tier-1 identity; mangled under name_noise)
  std::string physical_key;   // canonical node hier name, independent of aggregate provenance
  std::string truth;          // name_noise only: the original key (empty = key is original)
  std::string aggregate_key;  // empty unless this is an SROA leaf
  bool is_mem = false;
  // Explained without a counterpart of its own (dump_state and the stats name them; the pairing is unchanged): a
  // storage bit of a memory the other side keeps whole (a total or partial bank), that memory seen from its own side,
  // or a clock-gate latch synthesis inserted.
  bool bank_bit = false, lowered = false, clock_gate = false;
  uint64_t kind = 0;                  // op + bits + init fold (local identity)
  std::vector<uint32_t> preds;        // state cells feeding a data pin through comb
  std::vector<uint32_t> succs;        // state cells fed from a driver pin through comb
  std::vector<uint64_t> in_anchors;   // graph-input tokens feeding a data pin
  std::vector<uint64_t> out_anchors;  // graph-output tokens reached from a driver pin
  // Transitive closure over the state graph, with the min HOP DISTANCE (BFS
  // level). Distance-annotated resolved points are a deliberate refinement over
  // the paper's plain sets: a linear chain (in -> A -> B -> out) is permanently
  // ambiguous under {in}/{out} set equality, while (in,1)/(in,2) tells A from B.
  // Annotation only refines buckets, and lec re-verifies every pair anyway.
  // Built on first use (ensure_reach): only the cells tier-2 signs need it, and
  // a memory lowered to registers makes the all-cells closure quadratic.
  mutable std::shared_ptr<const Reach_list> reach_b;  // (index, dist>=1)
  mutable std::shared_ptr<const Reach_list> reach_f;
  uint64_t token = 0;  // nonzero = resolved (tier-1 seed or tier-2 pair)
  // Aggregate provenance reconstructed from a bus-expansion NAME (`x[i]`,
  // core/bus_name.hpp) when the aggregate_* attributes did not survive (a
  // netlist read back from Verilog). name_lane < 0 = not reconstructed.
  int32_t name_lane = -1;
  int32_t name_extent = 0;
  // `key` was rewritten by reconstruct_bus_groups (a regrouped `x[i]` bit or a
  // lone `x.flop_16` / `x_cgen1.l` renamed to `x`). The pairing is a
  // bus_name HINT; the compare-point obligations below re-verify it.
  bool name_reconstructed = false;
  bool name_partial = false;
  bool t1_pair = false, t1_group = false, t2_pair = false, physical_bridge = false, ambiguous = false;
  uint64_t kind_nw = 0;     // `kind` WITHOUT the width term (see collect_state)
  uint64_t kind_ni = 0;     // op + commit edge only: no init, no width (the reset-agnostic phase)
  bool has_init = false;    // a constant reset/initial value is attached
  std::string init;         // its serialization ("" when none)
  bool kind_clash = false;  // unpaired: cross-side SRP/ERP match refused by the
                            // kind fold (op/init — the pair precondition)
};

struct Support {
  std::vector<uint32_t> cells;
  std::vector<uint64_t> ins;
};

struct State_side {
  // Retain output cones only on request. Structural pairing normally needs
  // just their transpose (out_anchors), which loses direct input->output arcs.
  std::map<std::string, Support> outputs;
  std::vector<hhds::Node_class> sub_cuts;
  absl::flat_hash_set<uint64_t> ambiguous_ins;  // cut-Sub output tokens shared by several instances
  absl::flat_hash_map<uint64_t, uint32_t> input_ids;
  std::vector<State_cell> cells;
  absl::flat_hash_map<hhds::Class_index, uint32_t> index;  // node -> cells[] slot
  absl::flat_hash_map<uint64_t, std::string> label;        // explain only: RP token -> name
};

State_side collect_state(hhds::Graph* g, const Semdiff_options& opts, bool impl) {
  State_side ss;
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    auto op = gu::type_op_of(node);
    if (!is_persistent_state(node)) {
      if (opts.input_usage != Input_usage_mode::off && op == Ntype_op::Sub && is_cut(node, opts.blackbox_subs)) {
        ss.sub_cuts.push_back(node);
      }
      continue;
    }
    State_cell c;
    c.node = node;
    c.key = state_key(g, node);
    if (auto physical = normalize_reg_name(node.get_hier_name()); !physical.empty()) {
      c.physical_key = "n:" + physical;
    }
    if (auto origin = node.attr(livehd::attrs::aggregate_origin); origin.has()) {
      c.aggregate_key = normalize_reg_name(origin.get());
    }
    c.is_mem = op == Ntype_op::Memory;
    c.clock_gate = is_inserted_clock_gate(node.get_hier_name(), op, impl);
    c.kind = hcombine(hstr("\x01skind"), static_cast<uint64_t>(op));
    // COMMIT CLASS folds into the identity for Flop AND Latch,
    // mirroring the initial-value fold below. `posclk` means posedge-vs-negedge
    // on a flop and enable-active-high-vs-low on a latch; either way two cells
    // that commit on OPPOSITE edges are not the same state element and must not
    // be keyed alike. This is keying HYGIENE, not a soundness hole — the
    // compare-point obligation pass already catches a yosys-imported polarity
    // flip functionally — but a wrong key wastes a pairing slot and produces a
    // misleading diff.
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
      // Absent posclk == the default (posedge / active-high), so an unset pin
      // and an explicit `true` must fold IDENTICALLY or the two spellings of
      // the same cell would stop pairing.
      bool pos = true;
      if (auto pc = gu::get_driver_of_sink_name(node, "posclk"); pc.is_const()) {
        pos = !gu::const_of(pc).is_known_false();
      }
      c.kind = hcombine(c.kind, hstr(pos ? "\x01commit+" : "\x01commit-"));
    }
    c.kind_ni = c.kind;
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
      // Reset/init value folds into the identity — the LEC precondition:
      // state with differing reset values must never pair.
      if (auto init_d = gu::get_driver_of_sink_name(node, "initial"); init_d.is_const()) {
        c.has_init = true;
        c.init = gu::const_of(init_d).serialize();
        c.kind = hcombine(c.kind, hstr(c.init));
      }
    } else if (op == Ntype_op::Memory) {
      if (auto size_d = gu::get_driver_of_sink_name(node, "size"); size_d.is_const()) {
        c.kind = hcombine(c.kind, hstr(gu::const_of(size_d).serialize()));
      }
    }
    // WIDTH is folded in LAST, and kept in a separate twin, because it is the
    // one part of the pair precondition that is not an identity: independently
    // imported implementations can describe the SAME state element with
    // different valid widths. Folding width into the identity refused such
    // pairs as a "kind/init mismatch" -- the flops then got free, independent
    // power-on symbols and the miter could refute at step 1 on the initial value.
    //
    // Relaxing it is sound because the miter already crosses widths: query.cpp
    // mints ONE shared symbol per cut at the MIN width of the two sides and
    // Encoder::seed_state fits it to each side's local width with
    // BITVECTOR_SIGN_EXTEND / BITVECTOR_ZERO_EXTEND according to that side's
    // signedness (encode.cpp fit_to). The extra high bits are therefore not
    // assumed equal -- they are derived, and if they are observable the miter
    // still refutes.
    //
    // MEMORY is the exception and keeps width in its identity: the shared state
    // is a cvc5 ARRAY sort built from the exact `size x bits` shape, and there
    // is no extension path for an array element. Two memories of different data
    // width are genuinely different state.
    c.kind_nw = c.kind;
    if (c.is_mem) {
      c.kind_nw = hcombine(c.kind_nw, static_cast<uint64_t>(static_cast<uint32_t>(node_out_bits(node))));
      c.kind_ni = c.kind_nw;  // a memory keeps its shape (size folded above, width here)
    }
    c.kind = hcombine(c.kind, static_cast<uint64_t>(static_cast<uint32_t>(node_out_bits(node))));
    ss.index.emplace(node.get_class_index(), static_cast<uint32_t>(ss.cells.size()));
    ss.cells.push_back(std::move(c));
  }

  return ss;
}

// Most reports reuse the pairing walk directly. The matcher conservatively
// looks through Sub nodes. For a definition containing a cut Sub only, rerun
// this same walk after pairing with its interface as a boundary, so a child
// register cannot look like a bypass. Never feed the diagnostic back into
// SRP/ERP pairing or the proof.
void collect_support(hhds::Graph* g, State_side& ss, const Semdiff_options& opts, bool report_only = false) {
  const bool report = opts.input_usage != Input_usage_mode::off && (report_only || ss.sub_cuts.empty());
  const bool want_labels = opts.explain_noise > 0 || report;
  // Immediate sequential neighbors: BFS through comb nodes only, so each cell
  // records the state cells / graph IOs one comb hop away in the state graph.
  //
  // `walk` gathers the support of a set of driver pins: the state cells and
  // graph-input tokens their comb fan-in reaches (a state cell or an input ends
  // a path, a constant carries nothing). Cells share fan-in: every entry of a
  // large array register reads the same enable logic, so a comb node a second
  // walk reaches has its own support computed once (`memo`), and later walks
  // stop there and take it whole. The entries stay within a budget; past it
  // every walk is the plain one. The union is the same set the plain walk
  // finds either way; only the work changes.
  constexpr size_t memo_budget = size_t{1} << 27;  // cell + input entries
  size_t memo_used = 0;
  absl::flat_hash_map<hhds::Class_index, Support> memo;
  absl::flat_hash_map<hhds::Class_index, uint32_t> hits;
  // Per-walk membership of a cell: marked when its stamp is the walk's. The
  // outer walk and the memo walk it starts each have their own.
  struct Marks {
    std::vector<uint32_t> cell;
    uint32_t stamp = 0;
    void next(size_t n) {
      if (cell.size() != n) {
        cell.assign(n, 0);
        stamp = 0;
      }
      if (++stamp == 0) {
        std::fill(cell.begin(), cell.end(), 0);
        stamp = 1;
      }
    }
  } outer_marks, memo_marks;
  auto push_operands = [](const hhds::Node_class& m, std::vector<hhds::Pin_class>& work) {
    for_each_inp_operand(m, [&](const hhds::Pin_class&, const hhds::Pin_class& driver) {
      work.push_back(driver);
      return true;
    });
  };
  // Match a cut instance by the same key as its compare point. Resolve
  // ports by declared name, since their numeric ids are library-local.
  absl::flat_hash_map<hhds::Class_index, absl::flat_hash_map<hhds::Port_id, std::string>> sub_ports;
  // Unnamed stateful instances of one def share a key: none of them is identified.
  absl::flat_hash_map<std::string, uint32_t> sub_keys;
  if (report_only) {
    for (const auto& node : ss.sub_cuts) {
      ++sub_keys[cut_point_key(g, node)];
    }
    for (const auto& node : ss.sub_cuts) {
      auto& ports = sub_ports[node.get_class_index()];
      if (auto io = node.get_subnode_io()) {
        for (const auto& p : io->get_output_pin_decls()) {
          ports.emplace(p.port_id, cut_point_key(g, node) + "." + std::string(p.name));
        }
      }
    }
  }
  // memoize=false (a memo entry being computed) reads entries but makes none.
  auto walk = [&](auto& self, std::vector<hhds::Pin_class>& work, Support& out, bool memoize) -> void {
    Marks& marks = memoize ? outer_marks : memo_marks;
    marks.next(ss.cells.size());
    absl::flat_hash_set<hhds::Class_index> seen;
    absl::flat_hash_set<uint64_t> ins;
    auto add_cell = [&](uint32_t i) {
      if (marks.cell[i] != marks.stamp) {
        marks.cell[i] = marks.stamp;
        out.cells.push_back(i);
      }
    };
    auto add_in = [&](uint64_t t) {
      if (ins.insert(t).second) {
        out.ins.push_back(t);
      }
    };
    while (!work.empty()) {
      auto drv = work.back();
      work.pop_back();
      if (drv.is_invalid() || drv.is_const()) {
        continue;
      }
      if (gu::is_graph_input_pin(drv)) {
        uint64_t t = hcombine(hstr("\x01in"), hstr(drv.get_pin_name()));
        if (want_labels) {
          ss.label.try_emplace(t, "in:" + std::string{drv.get_pin_name()});
          if (report && !opts.matching_io_names) {
            ss.input_ids.try_emplace(t, static_cast<uint32_t>(drv.get_port_id()));
          }
        }
        add_in(t);
        continue;
      }
      auto m = drv.get_master_node();
      const auto ci = m.get_class_index();
      if (auto it = ss.index.find(ci); it != ss.index.end()) {
        add_cell(it->second);
        continue;
      }
      if (report_only) {
        if (auto it = sub_ports.find(ci); it != sub_ports.end()) {
          const auto port = it->second.find(drv.get_port_id());
          auto label = port == it->second.end() ? std::format("{}.{}", cut_point_key(g, m), static_cast<uint32_t>(drv.get_port_id())) : port->second;
          auto t = hcombine(hstr("\x01sub-out"), hstr(label));
          ss.label.try_emplace(t, std::move(label));
          if (sub_keys.at(cut_point_key(g, m)) > 1) {
            ss.ambiguous_ins.insert(t);
          }
          add_in(t);
          continue;
        }
      }
      if (!seen.insert(ci).second) {
        continue;
      }
      auto mit = memo.find(ci);
      if (mit == memo.end() && memoize && memo_used < memo_budget && ++hits[ci] >= 2) {
        Support sup;
        std::vector<hhds::Pin_class> sub;
        push_operands(m, sub);
        self(self, sub, sup, false);
        memo_used += sup.cells.size() + sup.ins.size();
        mit = memo.emplace(ci, std::move(sup)).first;
      }
      if (mit != memo.end()) {
        for (uint32_t i : mit->second.cells) {
          add_cell(i);
        }
        for (uint64_t t : mit->second.ins) {
          add_in(t);
        }
        continue;
      }
      push_operands(m, work);
    }
  };
  for (auto& c : ss.cells) {
    auto op = gu::type_op_of(c.node);

    // Backward: data-pin fan-in.
    std::vector<hhds::Pin_class> work;
    for_each_inp_operand(c.node, [&](const hhds::Pin_class& sink, const hhds::Pin_class& driver) {
      if (data_sink_port(op, sink.get_port_id())) {
        work.push_back(driver);
      }
      return true;
    });
    Support sup;
    walk(walk, work, sup, true);
    c.preds = std::move(sup.cells);
    c.in_anchors = std::move(sup.ins);
    std::sort(c.preds.begin(), c.preds.end());
    std::sort(c.in_anchors.begin(), c.in_anchors.end());
  }

  // Forward neighbors are the transpose of the backward ones: a cell's succs
  // are the cells whose data-pin fan-in reaches it through comb (an edge on a
  // clock/reset pin of downstream state never counted, and the backward walk
  // only starts at data pins), and its output anchors are the graph outputs
  // whose fan-in reaches it. Walking each cell's fan-out instead floods the
  // whole downstream cone once per cell: every storage bit of a memory lowered
  // to registers re-walks the same read mux tree and everything it feeds.
  if (!report_only) {
    for (uint32_t x = 0; x < ss.cells.size(); ++x) {
      for (uint32_t p : ss.cells[x].preds) {
        ss.cells[p].succs.push_back(x);  // x ascending: each succs list is sorted and unique
      }
    }
  }
  if (auto onode = g->get_output_node(); !onode.is_invalid()) {
    for (const auto& sink : onode.inp_sorted_pins()) {
      const uint64_t t = hcombine(hstr("\x01out"), hstr(sink.get_pin_name()));
      if (want_labels) {
        ss.label.try_emplace(t, "out:" + std::string{sink.get_pin_name()});
      }
      std::vector<hhds::Pin_class> work;
      for (auto drv : sink.get_driver_pins()) {
        work.push_back(drv);
      }
      Support sup;
      walk(walk, work, sup, true);
      if (!report_only) {
        for (uint32_t i : sup.cells) {
          ss.cells[i].out_anchors.push_back(t);
        }
      }
      if (report) {
        auto key = opts.matching_io_names ? ss.label.at(t) : std::format("out:#{}", static_cast<uint32_t>(sink.get_port_id()));
        ss.outputs.emplace(std::move(key), std::move(sup));
      }
    }
    for (auto& c : ss.cells) {
      std::sort(c.out_anchors.begin(), c.out_anchors.end());
      c.out_anchors.erase(std::unique(c.out_anchors.begin(), c.out_anchors.end()), c.out_anchors.end());
    }
  }

  if (report_only) {
    for (const auto& node : ss.sub_cuts) {
      if (sub_keys.at(cut_point_key(g, node)) > 1) {
        continue;  // merging their cones would hide a swap between them
      }
      if (auto io = node.get_subnode_io()) {
        for (const auto& port : io->get_input_pin_decls()) {
          const auto sink = node.try_get_sink_pin(port.port_id);
          if (sink.is_invalid()) {
            continue;
          }
          std::vector<hhds::Pin_class> work;
          for (const auto& drv : sink.get_driver_pins()) {
            work.push_back(drv);
          }
          auto& sup = ss.outputs[cut_point_key(g, node) + "." + std::string(port.name)];
          walk(walk, work, sup, true);
        }
      }
    }
  }
}

// Transitive closure over the state graph (SRP/ERP accumulate ALL resolved
// points in the transitive cone, not just the frontier -- traversal passes
// through resolved and unresolved cells alike, so the closure is static; per
// round only the member tokens change). BFS => the stored distance is the MIN
// hop count. Computed once per cell; the matcher asks for all the cells it signs
// in one call.
void ensure_reach(const State_side& ss, std::span<const uint32_t> cells) {
  std::vector<uint32_t> todo;
  std::copy_if(cells.begin(), cells.end(), std::back_inserter(todo), [&](uint32_t i) { return ss.cells[i].reach_b == nullptr; });
  if (todo.empty()) {
    return;
  }
  for (const bool backward : {true, false}) {
    Reach_graph graph;
    for (const auto& c : ss.cells) {
      graph.add_node(backward ? c.preds : c.succs);
    }
    auto lists = reach_lists(graph, todo);
    for (size_t k = 0; k < todo.size(); ++k) {
      const auto& c = ss.cells[todo[k]];
      (backward ? c.reach_b : c.reach_f) = std::move(lists[k]);
    }
  }
}

// The resolved points of the cells of one side and their signatures. A pass over
// every cell reads all the closures, so what a member contributes is kept apart
// from the (large) State_cell and a signature is kept until a cell resolves.
// `drop` (optional) removes graph-input anchor tokens from the set -- the
// reset-agnostic phase's view, where a reset input carries no identity. In
// that view the cell's OWN membership of its closure is dropped too: a hold
// spelled as an enable pin has no self-loop, the same hold spelled as a
// data-path mux (`if (rst) q <= K; else if (en) q <= d;` read by slang) has one.
class Rp_signer {
public:
  using Items = std::vector<std::pair<uint64_t, uint32_t>>;

  explicit Rp_signer(const State_side& side, const absl::flat_hash_set<uint64_t>* drop = nullptr) : ss(side), own_member(drop == nullptr) {
    for (const auto& c : ss.cells) {
      for (auto [to, from] : {
               std::pair{ &in,  &c.in_anchors},
               std::pair{&out, &c.out_anchors}
      }) {
        std::copy_if(from->begin(), from->end(), std::back_inserter(to->tokens), [&](uint64_t t) { return drop == nullptr || !drop->contains(t); });
        to->first.push_back(to->tokens.size());
      }
    }
  }

  // Call it when a cell resolved.
  void forget() { stale = true; }

  // One direction's resolved points as (base token, min hop dist) items, sorted
  // and deduped: the cell's own IO anchors (dist 1), the closure members'
  // resolved tokens (their hop dist), and the members' IO anchors (dist+1).
  // Commutative by construction — this annotated set is the identity the
  // full-match compares, and what the explain dump renders/diffs.
  Items items(uint32_t cell, bool backward) {
    refresh();
    ensure_reach(ss, {&cell, 1});
    const auto& anchors = backward ? in : out;
    Items res;
    for (uint64_t t : anchors.of(cell)) {
      res.emplace_back(t, 1);
    }
    for (auto [i, d] : backward ? *ss.cells[cell].reach_b : *ss.cells[cell].reach_f) {
      if (i == cell && !own_member) {
        continue;
      }
      if (token[i] != 0) {
        res.emplace_back(token[i], d);
      }
      for (uint64_t t : anchors.of(i)) {
        res.emplace_back(t, d + 1);
      }
    }
    std::sort(res.begin(), res.end());
    res.erase(std::unique(res.begin(), res.end()), res.end());
    return res;
  }

  // The hash of the backward items and of the forward ones.
  std::pair<uint64_t, uint64_t> signature(uint32_t cell) {
    refresh();
    if (!signs[cell]) {
      signs[cell] = {hash_items(items(cell, true)), hash_items(items(cell, false))};
    }
    return *signs[cell];
  }

private:
  struct Anchors {
    std::vector<size_t> first{0};
    std::vector<uint64_t> tokens;
    [[nodiscard]] std::span<const uint64_t> of(uint32_t cell) const { return std::span{tokens}.subspan(first[cell], first[cell + 1] - first[cell]); }
  };

  static uint64_t hash_items(const Items& items) {
    uint64_t h = hstr("\x01rp");
    for (auto [t, d] : items) {
      h = hcombine(h, hcombine(t, d));
    }
    return h;
  }

  void refresh() {
    if (!stale) {
      return;
    }
    stale = false;
    signs.assign(ss.cells.size(), std::nullopt);
    token.clear();
    for (const auto& c : ss.cells) {
      token.push_back(c.token);
    }
  }

  const State_side& ss;
  bool own_member;
  Anchors in, out;
  bool stale = true;
  std::vector<uint64_t> token;
  std::vector<std::optional<std::pair<uint64_t, uint64_t>>> signs;
};

// Regroup `side`'s per-bit state cells named by the bus-expansion standard
// (core/bus_name.hpp: bit i of register `x` is `x[i]`; a Liberty cell model
// read back inline adds one trailing state segment, `x[i].flop_16`) into ONE
// logical aggregate `x`, so tier-1 pairs it with `other`'s single `x`
// exactly like the aggregate_* attribute provenance the direct synthesis
// graph carries. An unsplit one-bit register read back the same way
// (`x.flop_16`, bus_name::cell_state_owner) is renamed to `x` for a 1:1 pair.
// Deliberately narrow -- a hint, never an assumption:
//   * only 1-bit, non-memory cells without attribute provenance;
//   * the indices must be exactly 0..n-1, one cell each (a duplicate index,
//     e.g. two state elements inside one bit's cell model, or a gap drops the
//     whole group);
//   * `other` must hold exactly ONE non-memory cell named `x`, of width n,
//     and none of the group's own names; `side` must not also hold an `x`.
// Anything else keeps its per-bit identity and stays unpaired as before.
// The LEC consumer builds its own bit-level correspondence and re-verifies it.
// Inside semdiff the rename only PROPOSES the pair: build_sides keys every
// state cell's compare-point obligation by the seed it was matched with, never
// by its raw cut_point_key, so a renamed pair's din/enable/reset/initial
// operands are compared pairwise. Keyed by the raw names (`n:g` vs `n:g.l`)
// both obligations were one-sided and silently skipped, and a `g` vs `g.l`
// pair with swapped dins or a different reset constant PROVED with no solver.
// Every renamed cell is marked name_reconstructed (State_stats counts them).
void reconstruct_bus_groups(State_side& side, const State_side& other, bool project_bits) {
  auto name_of = [](const State_cell& c) { return normalize_reg_name(c.node.get_hier_name()); };
  // The DECLARED Q width (node_out_bits only sees connected driver pins).
  auto q_bits = [](const State_cell& c) {
    auto b = gu::bits_of(c.node.get_driver_pin(0));
    return b != 0 ? b : node_out_bits(c.node);
  };
  absl::flat_hash_map<std::string, uint32_t> other_by_name;  // name -> cell (UINT32_MAX = more than one)
  for (uint32_t i = 0; i < other.cells.size(); ++i) {
    for (auto n : {name_of(other.cells[i]), other.cells[i].key.starts_with("n:") ? other.cells[i].key.substr(2) : std::string{}}) {
      if (n.empty()) {
        continue;
      }
      auto [it, fresh] = other_by_name.try_emplace(std::move(n), i);
      if (!fresh && it->second != i) {
        it->second = UINT32_MAX;
      }
    }
  }
  absl::flat_hash_set<std::string> own_names;
  for (const auto& c : side.cells) {
    own_names.insert(name_of(c));
    if (c.key.starts_with("n:")) {
      own_names.insert(c.key.substr(2));
    }
  }
  struct Member {
    uint32_t cell;
    int64_t index;
  };
  absl::flat_hash_map<std::string, std::vector<Member>> groups;
  absl::flat_hash_map<std::string, std::vector<uint32_t>> lone;  // `r.<model state>` of an unsplit register
  for (uint32_t i = 0; i < side.cells.size(); ++i) {
    const auto& c = side.cells[i];
    if (!c.aggregate_key.empty() || c.is_mem || q_bits(c) != 1) {
      continue;
    }
    // The tier-1 key spelling first, then the hierarchical node name (a
    // flattened cell model's state keys by its own local pin name).
    // A name that already has an exact counterpart is not reconstructed.
    const std::string key_name = c.key.starts_with("n:") ? c.key.substr(2) : std::string{};
    const std::string hier = name_of(c);
    bool placed = false;
    for (const auto& name : {key_name, hier}) {
      if (auto p = livehd::bus_name::parse_register_piece(name, /*allow_model_suffix=*/true)) {
        if (!other_by_name.contains(name)) {
          groups[std::string{p->base}].push_back(Member{i, p->index});
        }
        placed = true;
        break;
      }
    }
    for (const auto& name : {key_name, hier}) {
      if (placed) {
        break;
      }
      if (auto owner = livehd::bus_name::cell_state_owner(name)) {
        if (!other_by_name.contains(name)) {
          lone[std::string{*owner}].push_back(i);
        }
        placed = true;
      }
    }
  }
  for (auto& [base, members] : groups) {
    const auto n = static_cast<int64_t>(members.size());
    if (n < (project_bits ? 1 : 2) || n > std::numeric_limits<int32_t>::max() || own_names.contains(base)) {
      continue;
    }
    auto oit = other_by_name.find(base);
    if (oit == other_by_name.end() || oit->second == UINT32_MAX) {
      continue;
    }
    const auto& wide = other.cells[oit->second];
    // Tier-1 pairs on the key, so the wide cell must carry exactly that key.
    const auto width = q_bits(wide);
    if (wide.is_mem || !wide.aggregate_key.empty() || wide.key != "n:" + base || width < n || (!project_bits && width != n)) {
      continue;
    }
    std::vector<uint8_t> seen(static_cast<size_t>(width), 0);
    bool ok = true;
    const auto lsb = wide.node.attr(livehd::attrs::packed_lsb).get_or(0);
    for (auto& m : members) {
      m.index = livehd::bus_name::ordinal_of(lsb, m.index);
      if (m.index < 0 || m.index >= width || seen[static_cast<size_t>(m.index)] != 0) {
        ok = false;
        break;
      }
      seen[static_cast<size_t>(m.index)] = 1;
    }
    if (!ok) {
      continue;
    }
    for (const auto& m : members) {
      auto& c = side.cells[m.cell];
      c.aggregate_key = base;
      c.key = "n:" + base;
      c.name_lane = static_cast<int32_t>(m.index);
      c.name_extent = static_cast<int32_t>(width);
      c.name_partial = n != width;
      c.name_reconstructed = true;
    }
  }
  // An unsplit register read back through its cell model: `r.flop_16` (or
  // `r_cgen1.flop_16`) is `r` when it is the ONLY such state under `r` and the
  // other side holds exactly one one-bit `r`.
  for (const auto& [owner, cells] : lone) {
    if (cells.size() != 1 || groups.contains(owner) || own_names.contains(owner)) {
      continue;
    }
    auto oit = other_by_name.find(owner);
    if (oit == other_by_name.end() || oit->second == UINT32_MAX) {
      continue;
    }
    const auto& wide = other.cells[oit->second];
    if (wide.is_mem || !wide.aggregate_key.empty() || wide.key != "n:" + owner || q_bits(wide) != 1) {
      continue;
    }
    side.cells[cells.front()].key = "n:" + owner;
    side.cells[cells.front()].name_reconstructed = true;
  }
}

// The registers of a memory lowered to flops keep one of several spellings below the memory's name: the wrapper's
// storage `<mem>.data` (one register for a single-entry memory), `<mem>.data[i]` (whole entries), `<mem>.data[i][b]`,
// or the flattened inline bus `<mem>._flat[k]` (normalize_reg_name). The ABC memory lowering wraps each memory in a
// module named after it whose cgen wrapper calls the memory `data`, so the decoded names gain that segment:
// `<mem>.data._mem[i][b]`, `<mem>.data._mem[i]`, `<mem>.data._flat[k]`. Re-key them as the bank spelling
// `<mem>._mem[i]` / `<mem>._mem[i][b]` the memory-bank correspondence reads, now that the memory's shape is known. A
// key that does not fit the shape is left as it is (the bank then fails or reports the stray key).
void alias_storage(std::map<std::string, std::pair<std::string, int>>& candidates, const std::string& name, int entries, int width) {
  if (entries <= 0 || width <= 0) {
    return;
  }
  std::vector<std::pair<std::string, std::string>> moves;  // from, to
  const auto parse = [](std::string_view rest, std::vector<int64_t>& out) {
    out.clear();
    while (!rest.empty()) {
      if (rest.front() != '[') {
        return false;
      }
      const auto close = rest.find(']');
      if (close == std::string_view::npos || close == 1) {
        return false;
      }
      int64_t v = 0;
      const auto r = std::from_chars(rest.data() + 1, rest.data() + close, v);
      if (r.ec != std::errc() || r.ptr != rest.data() + close) {
        return false;
      }
      out.push_back(v);
      rest.remove_prefix(close + 1);
    }
    return true;
  };
  std::vector<int64_t> idx;
  for (const auto* stem : {".data._mem", ".data._flat", ".data", "._flat"}) {
    const auto prefix = name + stem;
    for (auto it = candidates.lower_bound(prefix); it != candidates.end() && it->first.starts_with(prefix); ++it) {
      const std::string_view rest = std::string_view(it->first).substr(prefix.size());
      if (!parse(rest, idx)) {
        continue;
      }
      const int bits = it->second.second;
      const std::string_view kind(stem);
      std::string to;
      if (kind == ".data._mem") {
        if (idx.size() == 2 && bits == 1 && idx[0] < entries && idx[1] < width) {
          to = std::format("{}._mem[{}][{}]", name, idx[0], idx[1]);
        } else if (idx.size() == 1 && bits == width && idx[0] < entries) {
          to = std::format("{}._mem[{}]", name, idx[0]);
        }
      } else if (kind == "._flat" || kind == ".data._flat") {
        if (idx.size() == 1 && bits == 1 && idx[0] < int64_t{entries} * width) {
          to = std::format("{}._mem[{}][{}]", name, idx[0] / width, idx[0] % width);
        }
      } else if (idx.empty()) {
        if (entries == 1 && bits == width) {
          to = std::format("{}._mem[0]", name);
        }
      } else if (idx.size() == 1) {
        if (entries > 1 && bits == width && idx[0] < entries) {
          to = std::format("{}._mem[{}]", name, idx[0]);
        } else if (entries == 1 && bits == 1 && idx[0] < width) {
          to = std::format("{}._mem[0][{}]", name, idx[0]);
        }
      } else if (idx.size() == 2 && bits == 1 && idx[0] < entries && idx[1] < width) {
        to = std::format("{}._mem[{}][{}]", name, idx[0], idx[1]);
      }
      if (!to.empty()) {
        moves.emplace_back(it->first, std::move(to));
      }
    }
  }
  for (auto& [from, to] : moves) {
    auto node = candidates.extract(from);
    node.key() = std::move(to);
    candidates.insert(std::move(node));  // a key already there wins: the bank sees the clash as it would without us
  }
}

// Tier-1 (name) + tier-2 (full-match) state pairing. Fills stats + the exported
// pair/unpaired lists, assigns resolved tokens, and reports per-cell outcomes
// under dump_state.
void pair_state(hhds::Graph* ga, hhds::Graph* gb, State_side& sa, State_side& sb, const Semdiff_options& opts, Match_result& res) {
  State_stats& st = res.state;
  // Bus-expansion names (`x[i]`) stand in for lost aggregate provenance
  // (before the logical totals, which count a regrouped bus once). Like the
  // physical bridge below, this is representation-only and must not undo the
  // name_noise experiment.
  if (opts.matching_names && opts.name_noise == 0.0) {
    // An inline memory wrapper adds one ".data" segment. A source
    // field can itself be called data, so prefer exact keys and only
    // remove the wrapper when the other side has its parent memory.
    auto memory_keys = [](const State_side& side) {
      absl::flat_hash_set<std::string> keys;
      for (const auto& cell : side.cells) {
        if (cell.is_mem) {
          keys.insert(cell.key);
        }
      }
      return keys;
    };
    const auto ma = memory_keys(sa);
    const auto mb = memory_keys(sb);
    auto unwrap = [](State_side& side, const auto& own, const auto& other) {
      for (auto& cell : side.cells) {
        if (cell.is_mem && cell.key.ends_with(".data") && !other.contains(cell.key)) {
          auto parent = cell.key.substr(0, cell.key.size() - 5);
          if (other.contains(parent) && !own.contains(parent)) {
            cell.key = std::move(parent);
          }
        }
      }
    };
    unwrap(sa, ma, mb);
    unwrap(sb, mb, ma);
    reconstruct_bus_groups(sa, sb, opts.project_state_bits);
    reconstruct_bus_groups(sb, sa, opts.project_state_bits);
  }
  if (opts.project_state_bits && opts.matching_names && opts.name_noise == 0.0) {
    auto registers = [](const State_side& side) {
      std::vector<livehd::state_match::Register_name> names;
      for (const auto& c : side.cells) {
        if (c.is_mem || !c.aggregate_key.empty()) {
          continue;
        }
        const auto width = gu::bits_of(c.node.get_driver_pin(0));
        names.push_back({std::string(c.node.get_hier_name()), normalize_reg_name(c.node.get_hier_name()), width != 0 ? width : node_out_bits(c.node),
                         c.node.attr(livehd::attrs::packed_lsb).get_or(0)});
      }
      return names;
    };
    res.state_projections = livehd::state_match::renamed_register_projections(registers(sa), registers(sb));
    st.projection_candidates = static_cast<uint32_t>(res.state_projections.size());
    auto memory_candidates = [&](State_side& memories, State_side& bank_side, bool memory_in_impl) {
      std::map<std::string, std::pair<std::string, int>> candidates;
      std::set<std::string> matched, other_memories;
      std::map<std::string, uint32_t> bank_cells;  // a candidate's hier name -> its cell
      for (const auto& c : memories.cells) {
        if (!c.is_mem) {
          matched.insert(normalize_reg_name(c.node.get_hier_name()));
        }
      }
      for (const auto& c : bank_side.cells) {
        auto name = normalize_reg_name(c.node.get_hier_name());
        if (c.is_mem) {
          other_memories.insert(name);
          continue;
        }
        if (gu::type_op_of(c.node) != Ntype_op::Flop) {
          continue;
        }
        const int width = gu::real_width(c.node.get_driver_pin(0));
        bank_cells.emplace(std::string(c.node.get_hier_name()), static_cast<uint32_t>(&c - bank_side.cells.data()));
        name = livehd::state_match::memory_bank_name(name);
        auto [it, fresh] = candidates.emplace(name, std::pair{std::string(c.node.get_hier_name()), width != 0 ? width : 1});
        if (!fresh && it->second.first != c.node.get_hier_name()) {
          it->second.second = -1;
        }
      }
      std::map<std::string, int> memory_counts;
      for (const auto& c : memories.cells) {
        if (c.is_mem) {
          ++memory_counts[normalize_reg_name(c.node.get_hier_name())];
        }
      }
      for (auto& c : memories.cells) {
        if (!c.is_mem) {
          continue;
        }
        const auto name = normalize_reg_name(c.node.get_hier_name());
        if (other_memories.contains(name) || memory_counts[name] != 1) {
          continue;
        }
        const auto size = gu::get_driver_of_sink_name(c.node, "size");
        const auto bits = gu::get_driver_of_sink_name(c.node, "bits");
        if (!size.is_const() || !bits.is_const()) {
          continue;
        }
        const int64_t entries = gu::const_of(size).to_just_i64(), width = gu::const_of(bits).to_just_i64();
        if (entries <= 0 || width <= 0 || entries > static_cast<int64_t>(candidates.size()) || width > std::numeric_limits<int>::max()) {
          continue;
        }
        alias_storage(candidates, name, static_cast<int>(entries), static_cast<int>(width));
        auto bank = livehd::state_match::memory_bank(name, static_cast<int>(entries), static_cast<int>(width), candidates, matched);
        int removed = 0;
        if (!bank) {
          // A memory lowered to registers whose unread bits synthesis removed: the surviving storage keeps its names.
          // Every candidate key below `<mem>._mem` must be a storage bit the coverage accounted for; a stray one (an
          // index out of the memory's range) means the names describe something else.
          bank = livehd::state_match::memory_bank_coverage(name, static_cast<int>(entries), static_cast<int>(width), candidates, matched, removed);
          if (bank) {
            size_t keys = 0;
            const auto prefix = name + "._mem[";
            for (auto it = candidates.lower_bound(prefix); it != candidates.end() && it->first.starts_with(prefix); ++it) {
              ++keys;
            }
            size_t covered = 0;
            for (int i = 0; i < static_cast<int>(entries); ++i) {
              covered += bank->entry_keys[i].empty() ? 0 : 1;
              for (const auto& bit : bank->bit_keys[i]) {
                covered += bit.empty() ? 0 : 1;
              }
            }
            if (keys != covered) {
              bank.reset();
            }
          }
        }
        if (!bank) {
          continue;
        }
        uint64_t storage = 0;
        for (int i = 0; i < static_cast<int>(entries); ++i) {
          if (const auto& key = bank->entry_keys[i]; !key.empty()) {
            storage += static_cast<uint64_t>(width);
            if (const auto it = bank_cells.find(key); it != bank_cells.end()) {
              bank_side.cells[it->second].bank_bit = true;
            }
          }
          for (const auto& key : bank->bit_keys[i]) {
            if (!key.empty()) {
              ++storage;
              if (const auto it = bank_cells.find(key); it != bank_cells.end()) {
                bank_side.cells[it->second].bank_bit = true;
              }
            }
          }
        }
        c.lowered = true;
        (memory_in_impl ? st.a_bank_bits : st.b_bank_bits) += storage;
        livehd::state_match::Memory_projection projection{
            std::string(c.node.get_hier_name()), static_cast<int>(entries), static_cast<int>(width), memory_in_impl, std::move(*bank), removed};
        if (removed == 0) {
          res.memory_projections.push_back(std::move(projection));
        } else {
          ++st.memory_partial_candidates;
          st.memory_partial_kept_bits += storage;
          st.memory_partial_removed_bits += static_cast<uint64_t>(removed);
          res.memory_partial_projections.push_back(std::move(projection));
        }
      }
    };
    memory_candidates(sa, sb, false);
    memory_candidates(sb, sa, true);
    st.memory_projection_candidates = static_cast<uint32_t>(res.memory_projections.size());
    if (opts.dump_state) {
      for (const auto& projection : res.memory_projections) {
        std::print("semdiff[state]: memory bank candidate '{}' ({}x{}, requires initial-state and transition proof)\n", projection.memory_key,
                   projection.entries, projection.bits);
      }
      for (const auto& projection : res.memory_partial_projections) {
        std::print("semdiff[state]: memory partial bank '{}' ({}x{}: {} of {} storage bits keep their names, {} removed)\n", projection.memory_key,
                   projection.entries, projection.bits, projection.entries * projection.bits - projection.removed_bits, projection.entries * projection.bits,
                   projection.removed_bits);
      }
    }
    if (opts.dump_state) {
      for (const auto& projection : res.state_projections) {
        std::print("semdiff[state]: projection candidate '{}' ->", projection.wide_key);
        for (const auto& bit : projection.bit_keys) {
          if (!bit.empty()) {
            std::print(" '{}'", bit);
          }
        }
        std::print(" (requires initial-state and transition proof)\n");
      }
    }
  }
  auto logical_total = [](const State_side& ss) {
    absl::flat_hash_set<std::string> groups;
    for (const auto& c : ss.cells) {
      groups.insert(c.aggregate_key.empty() ? std::format("physical:{}", c.node.get_debug_nid()) : std::format("aggregate:{}", c.aggregate_key));
    }
    return static_cast<uint32_t>(groups.size());
  };
  st.a_total = logical_total(sa);
  st.b_total = logical_total(sb);
  for (const auto& c : sa.cells) {
    st.a_mems += c.is_mem ? 1 : 0;
  }
  for (const auto& c : sb.cells) {
    st.b_mems += c.is_mem ? 1 : 0;
  }

  // name_noise experiment (NL2NL-style): destroy a deterministic pseudo-random
  // fraction of IMPL-side keys — selected by key hash, so a colliding key group
  // noises as a unit and the selection is reproducible per seed. The original
  // key is kept as ground truth, so tier-2 recovery is scored for CORRECTNESS,
  // not just coverage.
  if (opts.name_noise > 0.0) {
    const auto threshold = static_cast<uint64_t>(opts.name_noise * 1e6);
    for (auto& c : sb.cells) {
      if (mix64(hstr(c.key) ^ mix64(opts.noise_seed)) % 1000000 < threshold) {
        c.truth = c.key;
        c.key += "\x01!noise";
        ++st.noised;
      }
    }
  }

  // An aggregate attribute is source provenance, not part of a physical
  // register's identity. It commonly survives the direct Pyrope graph but is
  // (correctly) absent after that graph is emitted as Verilog and read back.
  // Bridge that asymmetric representation before aggregate-name matching:
  // exact, unique canonical physical names remain a certain tier-1 match.
  //
  // Keep this deliberately narrower than ordinary name matching. When both
  // sides retain aggregate provenance the existing aggregate path below owns
  // monolithic-vs-SROA correspondence; when neither does, their state_key is
  // already the physical name. The name-noise experiment must also be allowed
  // to destroy matches, so it bypasses this representation-only bridge.
  absl::flat_hash_set<std::string> bridged_aggregate_groups;
  if (opts.matching_names && opts.name_noise == 0.0) {
    absl::flat_hash_map<std::string, std::vector<uint32_t>> aphysical, bphysical;
    for (uint32_t i = 0; i < sa.cells.size(); ++i) {
      if (!sa.cells[i].physical_key.empty()) {
        aphysical[sa.cells[i].physical_key].push_back(i);
      }
    }
    for (uint32_t i = 0; i < sb.cells.size(); ++i) {
      if (!sb.cells[i].physical_key.empty()) {
        bphysical[sb.cells[i].physical_key].push_back(i);
      }
    }
    for (const auto& [key, av] : aphysical) {
      auto it = bphysical.find(key);
      if (it == bphysical.end() || av.size() != 1 || it->second.size() != 1) {
        continue;
      }
      auto& ca = sa.cells[av.front()];
      auto& cb = sb.cells[it->second.front()];
      if (ca.aggregate_key.empty() == cb.aggregate_key.empty()) {
        continue;
      }
      const uint64_t tok = hcombine(hstr("\x01physical-state"), hstr(key));
      ca.token = tok;
      ca.t1_pair = true;
      ca.physical_bridge = true;
      cb.token = tok;
      cb.t1_pair = true;
      cb.physical_bridge = true;
      if (!ca.aggregate_key.empty()) {
        bridged_aggregate_groups.insert("a:" + ca.aggregate_key);
      } else {
        bridged_aggregate_groups.insert("b:" + cb.aggregate_key);
      }
    }
  }

  // Tier-1: state_key across the sides. 1:1 => a certain pair; a colliding key
  // present on both sides => one symmetric group (seeded alike, exactly the
  // matching_names contract); a one-sided key stays unresolved.
  absl::flat_hash_map<std::string, std::vector<uint32_t>> akeys, bkeys;
  for (uint32_t i = 0; i < sa.cells.size(); ++i) {
    akeys[sa.cells[i].key].push_back(i);
  }
  for (uint32_t i = 0; i < sb.cells.size(); ++i) {
    bkeys[sb.cells[i].key].push_back(i);
  }
  if (opts.matching_names) {
    auto valid_aggregate_group = [](const State_side& ss, const std::vector<uint32_t>& group) {
      if (group.size() <= 1) {
        return true;  // the opposite side may be the unexpanded aggregate
      }
      absl::flat_hash_set<int32_t> ordinals;
      absl::flat_hash_map<int32_t, int32_t> ordinal_to_source;
      std::vector<std::pair<int32_t, int32_t>> packed_ranges;
      int32_t declared_extent = 0;
      bool projected = false;
      for (uint32_t i : group) {
        const auto& c = ss.cells[i];
        if (c.aggregate_key.empty()) {
          return false;
        }
        if (c.name_lane >= 0) {
          // Name-reconstructed lane: one bit at its own index.
          if (declared_extent == 0) {
            declared_extent = c.name_extent;
          } else if (declared_extent != c.name_extent) {
            return false;
          }
          projected |= c.name_partial;
          if (c.name_lane >= c.name_extent || !ordinals.insert(c.name_lane).second) {
            return false;
          }
          ordinal_to_source.try_emplace(c.name_lane, c.name_lane);
          packed_ranges.emplace_back(c.name_lane, c.name_lane + 1);
          continue;
        }
        auto extent = c.node.attr(livehd::attrs::aggregate_extent);
        auto lane = c.node.attr(livehd::attrs::aggregate_lane_ordinal);
        auto source = c.node.attr(livehd::attrs::aggregate_source_index);
        auto offset = c.node.attr(livehd::attrs::aggregate_bit_offset);
        auto width = c.node.attr(livehd::attrs::aggregate_bit_width);
        if (!extent.has() || !lane.has() || !source.has() || !offset.has() || !width.has() || extent.get() <= 0 || lane.get() < 0 || lane.get() >= extent.get()
            || offset.get() < 0 || width.get() <= 0 || offset.get() > std::numeric_limits<int32_t>::max() - width.get()) {
          return false;
        }
        if (declared_extent == 0) {
          declared_extent = extent.get();
        } else if (declared_extent != extent.get()) {
          return false;
        }
        ordinals.insert(lane.get());
        auto [source_it, inserted] = ordinal_to_source.try_emplace(lane.get(), source.get());
        if (!inserted && source_it->second != source.get()) {
          return false;
        }
        packed_ranges.emplace_back(offset.get(), offset.get() + width.get());
      }
      // Struct arrays can have several field leaves per lane. The distinct lane
      // ordinals must cover the declared extent and the absolute bit ranges
      // must reassemble one gap-free, non-overlapping packed value.
      if (!projected && ordinals.size() != static_cast<size_t>(declared_extent)) {
        return false;
      }
      std::sort(packed_ranges.begin(), packed_ranges.end());
      int32_t cursor = 0;
      for (const auto& [lo, hi] : packed_ranges) {
        if (lo < cursor || (!projected && lo != cursor)) {
          return false;
        }
        cursor = hi;
      }
      return cursor > 0;
    };
    for (auto& [key, av] : akeys) {
      auto it = bkeys.find(key);
      if (it == bkeys.end()) {
        continue;
      }
      uint64_t tok = hcombine(hstr("\x01state"), hstr(key));
      if (opts.explain_noise > 0) {
        sa.label.try_emplace(tok, "st:" + key);
        sb.label.try_emplace(tok, "st:" + key);
      }
      const bool one = av.size() == 1 && it->second.size() == 1;
      const bool aggregate_pair = !one && valid_aggregate_group(sa, av) && valid_aggregate_group(sb, it->second)
                                  && (std::any_of(av.begin(), av.end(), [&](uint32_t i) { return !sa.cells[i].aggregate_key.empty(); })
                                      || std::any_of(it->second.begin(), it->second.end(), [&](uint32_t i) { return !sb.cells[i].aggregate_key.empty(); }));
      if (!one && !aggregate_pair) {
        // A colliding name that is not a complete reconstructed aggregate gets
        // no tier-1 token; tier-2 can still decide it conservatively.
        st.a_name_grouped += static_cast<uint32_t>(av.size());
        st.b_name_grouped += static_cast<uint32_t>(it->second.size());
        continue;
      }
      // A key that matched on both sides only because reconstruct_bus_groups
      // rewrote one of them is a hint-based correspondence (see there).
      if (std::any_of(av.begin(), av.end(), [&](uint32_t i) { return sa.cells[i].name_reconstructed; })
          || std::any_of(it->second.begin(), it->second.end(), [&](uint32_t i) { return sb.cells[i].name_reconstructed; })) {
        ++st.name_reconstructed;
      }
      if (std::any_of(av.begin(), av.end(), [&](uint32_t i) { return sa.cells[i].name_partial; })
          || std::any_of(it->second.begin(), it->second.end(), [&](uint32_t i) { return sb.cells[i].name_partial; })) {
        ++st.projected_name_pairs;
      }
      for (uint32_t i : av) {
        sa.cells[i].token = tok;
        sa.cells[i].t1_pair = true;
        sa.cells[i].t1_group = false;
        sa.cells[i].physical_bridge = false;
      }
      for (uint32_t i : it->second) {
        sb.cells[i].token = tok;
        sb.cells[i].t1_pair = true;
        sb.cells[i].t1_group = false;
        sb.cells[i].physical_bridge = false;
      }
      ++st.name_pairs;
      st.name_pairs_mem += sa.cells[av.front()].is_mem ? 1 : 0;
    }

    // State statistics count a reconstructed aggregate as one logical state.
    // Count a physical bridge only when every leaf in that aggregate found its
    // exact counterpart and the regular aggregate matcher above did not take
    // ownership of the group. A partial bridge still seeds its certain leaf
    // pairs but does not claim the logical aggregate was fully paired.
    for (const auto& group : bridged_aggregate_groups) {
      const bool on_a = group.starts_with("a:");
      const std::string key = group.substr(2);
      const auto& side = on_a ? sa : sb;
      bool complete = true;
      bool is_mem = false;
      for (const auto& c : side.cells) {
        if (c.aggregate_key == key) {
          complete &= c.physical_bridge;
          is_mem |= c.is_mem;
        }
      }
      if (complete) {
        ++st.name_pairs;
        st.name_pairs_mem += is_mem ? 1 : 0;
      }
    }
  }

  // Caller-supplied certain pairs (lec.match): resolve each side by hier name
  // (the lec keying basis) or by the tier-1 state_key spelling, and give the
  // pair a shared resolved token — an anchor exactly like a name match. Names
  // that don't resolve 1:1 or land on an already-resolved cell are skipped
  // (the consumer owns the validity of its explicit pairs, and lec re-verifies
  // every downstream tier-2 pair anyway).
  if (!opts.seed_pairs.empty()) {
    constexpr uint32_t kDup = UINT32_MAX;
    auto build_lookup = [](State_side& ss) {
      absl::flat_hash_map<std::string, uint32_t> m;
      auto add = [&](std::string n, uint32_t i) {
        if (n.empty()) {
          return;
        }
        auto [it, ins] = m.try_emplace(std::move(n), i);
        if (!ins && it->second != i) {
          it->second = kDup;
        }
      };
      for (uint32_t i = 0; i < ss.cells.size(); ++i) {
        add(normalize_reg_name(ss.cells[i].node.get_hier_name()), i);
        if (const auto& k = ss.cells[i].key; k.starts_with("n:")) {
          add(k.substr(2), i);
        }
      }
      return m;
    };
    auto la = build_lookup(sa);
    auto lb = build_lookup(sb);
    for (const auto& [an, bn] : opts.seed_pairs) {
      auto ia = la.find(normalize_reg_name(an));
      auto ib = lb.find(normalize_reg_name(bn));
      if (ia == la.end() || ib == lb.end() || ia->second == kDup || ib->second == kDup) {
        continue;
      }
      auto& ca = sa.cells[ia->second];
      auto& cb = sb.cells[ib->second];
      if (ca.token != 0 || cb.token != 0) {
        continue;  // already resolved by tier-1
      }
      uint64_t tok = hcombine(hstr("\x01seed"), hstr(normalize_reg_name(an)));
      ca.token = tok;
      ca.t1_pair = true;
      cb.token = tok;
      cb.t1_pair = true;
      ++st.seed_pairs;
    }
  }

  // Tier-2 fixed point: bucket the still-unresolved cells by (kind, SRP, ERP);
  // a 1:1 bucket across the sides pairs, the pair becomes a resolved point, and
  // the sharpened signatures go around again — until a round adds nothing or
  // synalign_maxiter caps it. Tier-1-complete common path: no unresolved cell
  // on a side means nothing can pair — the signature pass never runs
  // (acceptance: all-names-match designs do zero tier-2 work).
  auto has_unresolved = [](const State_side& ss) {
    for (const auto& c : ss.cells) {
      if (c.token == 0) {
        return true;
      }
    }
    return false;
  };
  if (opts.state_pairing && has_unresolved(sa) && has_unresolved(sb)) {
    const uint32_t maxiter = std::max<uint32_t>(1, opts.synalign_maxiter);
    // TWO PHASES. The strict phase keeps the declared width in the identity, so
    // when both a same-width and a different-width candidate exist the
    // same-width one is taken first and nothing that pairs today changes. Only
    // the residue that STILL has no counterpart is then retried width-blind
    // (see collect_state for why that is sound). Doing it the other way round
    // would let a width-crossing pair win a slot from an exact one.
    //
    // A THIRD, reset-agnostic phase then retries what is still unpaired with
    // the reset/initial value out of the identity and every graph input that
    // drives a state cell's reset pin (on EITHER side) out of the fan-in
    // anchors. It pairs the same register written two ways -- a reset pin with
    // a reset value on one side, the reset folded into the data path of an
    // init-less flop on the other (a Verilog `if (rst) q <= K` read by slang,
    // against a Pyrope `reg q:[reset_pin=rst] = K`) -- which the first two
    // phases see as different anchors AND a different kind. It only admits a
    // pair whose REF cell has no initial value (or the same one): an init-less
    // reference register holds an unknown, don't-care power-on value, so the
    // pair's relation is initially true by choosing it equal to the impl's
    // (validate_uncertain_pairs applies the same rule), and lec re-verifies
    // the pair like any tier-2 pair.
    int phase = 0;                           // 0 strict, 1 width-blind, 2 reset-agnostic
    absl::flat_hash_set<uint64_t> reset_in;  // graph-input anchors that reach a reset pin
    for (auto* g : {ga, gb}) {
      for (auto node : g->body().nodes(hhds::Node_order::forward)) {
        if (!is_persistent_state(node)) {
          continue;
        }
        const auto op = gu::type_op_of(node);
        if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Memory) {
          continue;
        }
        auto rst = gu::get_driver_of_sink_name(node, op == Ntype_op::Memory ? "reset" : "reset_pin");
        if (rst.is_invalid() || rst.is_const()) {
          continue;
        }
        // The reset condition's own (small) comb cone: `rst`, `!rst_n`, `rst == 1`.
        std::vector<hhds::Pin_class> work{rst};
        absl::flat_hash_set<hhds::Class_index> seen;
        while (!work.empty() && seen.size() < 32) {
          auto drv = work.back();
          work.pop_back();
          if (gu::is_graph_input_pin(drv)) {
            reset_in.insert(hcombine(hstr("\x01in"), hstr(drv.get_pin_name())));
            continue;
          }
          if (drv.is_const()) {
            continue;
          }
          auto m = drv.get_master_node();
          if (is_persistent_state(m) || !seen.insert(m.get_class_index()).second) {
            continue;
          }
          for_each_inp_operand(m, [&](const hhds::Pin_class&, const hhds::Pin_class& d) {
            work.push_back(d);
            return true;
          });
        }
      }
    }
    for (const auto* ss : {&sa, &sb}) {
      std::vector<uint32_t> to_sign;
      for (uint32_t i = 0; i < ss->cells.size(); ++i) {
        if (ss->cells[i].token == 0 && !ss->cells[i].bank_bit) {
          to_sign.push_back(i);
        }
      }
      ensure_reach(*ss, to_sign);
    }
    struct Side_signs {
      const State_side& ss;
      Rp_signer plain, no_reset;
    };
    Side_signs asign{
        sa, Rp_signer{sa},
         Rp_signer{sa, &reset_in}
    };
    Side_signs bsign{
        sb, Rp_signer{sb},
         Rp_signer{sb, &reset_in}
    };
    for (uint32_t round = 1; round <= maxiter; ++round) {
      absl::flat_hash_map<uint64_t, std::vector<uint32_t>> asig, bsig;
      const bool relaxed = phase >= 1;
      auto sig_of = [&](Side_signs& side, uint32_t i) {
        const auto& c = side.ss.cells[i];
        const auto [backward, forward] = (phase == 2 ? side.no_reset : side.plain).signature(i);
        const uint64_t kind = phase == 2 ? hcombine(hstr("\x01noreset"), c.kind_ni) : relaxed ? c.kind_nw : c.kind;
        return hcombine(hcombine(kind, backward), forward);
      };
      // The reset-agnostic phase is for registers only: a memory pair is also a
      // confident collapse hint to lec (a_mem_diverged), so it keeps its reset
      // anchors. A storage bit of a memory the other side keeps whole already
      // has its counterpart (the bank), and a register never pairs with a
      // memory, so it is not signed: a cache lowered to flops is most of a
      // netlist's state.
      auto bucket = [&]() {
        asig.clear();
        bsig.clear();
        for (uint32_t i = 0; i < sa.cells.size(); ++i) {
          if (sa.cells[i].token == 0 && !sa.cells[i].bank_bit && (phase < 2 || !sa.cells[i].is_mem)) {
            asig[sig_of(asign, i)].push_back(i);
          }
        }
        for (uint32_t i = 0; i < sb.cells.size(); ++i) {
          if (sb.cells[i].token == 0 && !sb.cells[i].bank_bit && (phase < 2 || !sb.cells[i].is_mem)) {
            bsig[sig_of(bsign, i)].push_back(i);
          }
        }
      };
      bucket();
      bool progress = false;
      for (auto& [sig, av] : asig) {
        auto it = bsig.find(sig);
        if (it == bsig.end()) {
          continue;
        }
        // Reset-agnostic phase: the init-less-REFERENCE precondition above.
        const bool init_ok = phase < 2 || av.size() != 1 || it->second.size() != 1 || !sa.cells[av.front()].has_init
                             || (sb.cells[it->second.front()].has_init && sa.cells[av.front()].init == sb.cells[it->second.front()].init);
        if (av.size() == 1 && it->second.size() == 1 && init_ok) {
          uint64_t tok = hcombine(hstr("\x02pair"), sig);
          if (opts.explain_noise > 0) {
            sa.label.try_emplace(tok, "pair:" + sa.cells[av.front()].key);
            sb.label.try_emplace(tok, "pair:" + sa.cells[av.front()].key);
          }
          sa.cells[av.front()].token = tok;
          sa.cells[av.front()].t2_pair = true;
          sb.cells[it->second.front()].token = tok;
          sb.cells[it->second.front()].t2_pair = true;
          ++st.full_pairs;
          st.full_pairs_mem += sa.cells[av.front()].is_mem ? 1 : 0;
          // Export the concrete pair for the LEC consumer: raw hier names (the
          // node name attr lec keys flops by — NOT the driver-pin-based
          // state_key, which a reader may stamp differently).
          res.state_pairs.push_back(
              State_pair{sa.cells[av.front()].node.get_hier_name(), sb.cells[it->second.front()].node.get_hier_name(), sa.cells[av.front()].is_mem, round});
          progress = true;
          if (const auto& bt = sb.cells[it->second.front()].truth; !bt.empty()) {
            ++st.noised_recovered;
            st.noised_correct += bt == sa.cells[av.front()].key ? 1 : 0;
          }
          if (opts.dump_state) {
            std::print("semdiff[state]: full-match '{}' ({}) <-> '{}' ({}) round {}\n", sa.cells[av.front()].key, ga->get_name(),
                       sb.cells[it->second.front()].key, gb->get_name(), round);
          }
        }
      }
      if (progress) {
        st.rounds = round;
        for (auto* side : {&asign, &bsign}) {
          side->plain.forget();
          side->no_reset.forget();
        }
      }
      if (!progress && phase < 2 && round < maxiter) {
        // The strict phase converged. Anything still unresolved could not find a
        // same-width counterpart; retry it width-blind before declaring it
        // unpaired, and then reset-agnostic. This is the phase switch, not a
        // terminal round.
        ++phase;
        continue;
      }
      if ((!progress || round == maxiter) && phase == 2) {
        // Classify the residue (ambiguous / diverged memory) exactly as the
        // width-blind phase did before the reset-agnostic one existed.
        phase = 1;
        bucket();
      }
      if (!progress || round == maxiter) {
        // Terminal round (converged, or capped by synalign_maxiter): cells
        // stuck in a both-sided but non-1:1 bucket are the AMBIGUOUS residue
        // (matcher headroom), distinct from no-counterpart. Cells that paired
        // THIS round carry a token and are excluded downstream.
        for (auto& [sig, av] : asig) {
          auto it = bsig.find(sig);
          if (it == bsig.end()) {
            continue;
          }
          if (av.size() != 1 || it->second.size() != 1) {
            for (uint32_t i : av) {
              sa.cells[i].ambiguous = true;
            }
            for (uint32_t i : it->second) {
              sb.cells[i].ambiguous = true;
            }
          }
        }

        // Kind-clash diagnostic: an unresolved cell whose SRP/ERP exist on the
        // other side only under a DIFFERENT kind (op/bits/init fold) was
        // refused by the pair precondition, not by structure — reported as
        // "kind/init mismatch" instead of "no full match" (a renamed flop
        // whose reset value was also edited is this class, and the report is
        // the user's cue to check the reset).
        // Structure-only probe: what would have matched if the pair
        // precondition were dropped entirely. With width no longer in the
        // identity for a flop, a `kind_clash` now means the op, the commit edge
        // or the RESET VALUE genuinely differ -- which is what the report tells
        // the user to go check.
        auto nokind_sig = [&](Side_signs& side, uint32_t i) {
          const auto [backward, forward] = side.plain.signature(i);
          return hcombine(backward, forward);
        };
        absl::flat_hash_set<uint64_t> a_nk, b_nk;
        for (uint32_t i = 0; i < sa.cells.size(); ++i) {
          if (sa.cells[i].token == 0 && !sa.cells[i].bank_bit) {
            a_nk.insert(nokind_sig(asign, i));
          }
        }
        for (uint32_t i = 0; i < sb.cells.size(); ++i) {
          if (sb.cells[i].token == 0 && !sb.cells[i].bank_bit) {
            b_nk.insert(nokind_sig(bsign, i));
          }
        }
        for (uint32_t i = 0; i < sa.cells.size(); ++i) {
          auto& c = sa.cells[i];
          c.kind_clash = c.token == 0 && !c.bank_bit && !c.ambiguous && b_nk.contains(nokind_sig(asign, i));
        }
        for (uint32_t i = 0; i < sb.cells.size(); ++i) {
          auto& c = sb.cells[i];
          c.kind_clash = c.token == 0 && !c.bank_bit && !c.ambiguous && a_nk.contains(nokind_sig(bsign, i));
        }

        // explain_noise: deep-dump noised-but-unrecovered impl cells against
        // their ground-truth ref twin — the mechanical "why no full match":
        // equal signatures => ambiguity (list the bucket), differing => show
        // exactly which (anchor, dist) items diverge, kind mismatch called out.
        if (opts.explain_noise > st.explained) {
          auto lbl = [](const State_side& ss, uint64_t base) {
            auto it2 = ss.label.find(base);
            return it2 == ss.label.end() ? std::format("tok:{:x}", base) : it2->second;
          };
          auto items_str = [&](const State_side& ss, const std::vector<std::pair<uint64_t, uint32_t>>& items) {
            std::string s;
            size_t shown = 0;
            for (auto [t, d] : items) {
              if (shown++ == 24) {
                s += std::format(" …(+{} more)", items.size() - 24);
                break;
              }
              s += std::format(" ({},{})", lbl(ss, t), d);
            }
            return s;
          };
          auto print_diff = [&](std::string_view what, uint32_t cr, uint32_t ci, bool backward) {
            auto ri = asign.plain.items(cr, backward);
            auto ii = bsign.plain.items(ci, backward);
            std::vector<std::pair<uint64_t, uint32_t>> only_r, only_i;
            std::set_difference(ri.begin(), ri.end(), ii.begin(), ii.end(), std::back_inserter(only_r));
            std::set_difference(ii.begin(), ii.end(), ri.begin(), ri.end(), std::back_inserter(only_i));
            if (only_r.empty() && only_i.empty()) {
              std::print("    {} sets EQUAL ({} items)\n", what, ri.size());
              return;
            }
            std::print("    {} diff: only-ref{} | only-impl{}\n", what, items_str(sa, only_r), items_str(sb, only_i));
          };
          for (uint32_t j = 0; j < sb.cells.size() && opts.explain_noise > st.explained; ++j) {
            auto& ci = sb.cells[j];
            if (ci.truth.empty() || ci.token != 0) {
              continue;
            }
            ++st.explained;
            uint64_t isig = sig_of(bsign, j);
            size_t ibkt = bsig.contains(isig) ? bsig[isig].size() : 0;
            size_t abkt = asig.contains(isig) ? asig[isig].size() : 0;
            std::print("semdiff[explain] def '{}': impl '{}' ({} bits {}) noised, UNRECOVERED — same-sig candidates ref/impl {}/{}\n", gb->get_name(), ci.truth,
                       Ntype::get_name(gu::type_op_of(ci.node)), node_out_bits(ci.node), abkt, ibkt);
            std::print("    impl SRP:{}\n", items_str(sb, bsign.plain.items(j, true)));
            std::print("    impl ERP:{}\n", items_str(sb, bsign.plain.items(j, false)));
            auto tw = akeys.find(ci.truth);
            if (tw == akeys.end() || tw->second.size() != 1) {
              std::print("    ref ground-truth twin '{}': not present 1:1 on ref side ({} candidates) — defs differ\n", ci.truth,
                         tw == akeys.end() ? 0 : tw->second.size());
              continue;
            }
            const uint32_t r = tw->second.front();
            const auto& cr = sa.cells[r];
            if (cr.token != 0) {
              std::print("    ref twin resolved elsewhere as {} — impl cell lost it (twin paired before this cell disambiguated)\n", lbl(sa, cr.token));
              continue;
            }
            if (cr.kind != ci.kind) {
              std::print("    KIND differs (op/bits/init fold) — pair precondition refuses regardless of structure\n");
            }
            if (sig_of(asign, r) == isig) {
              std::string mem_r, mem_i;
              size_t shown = 0;
              for (uint32_t i2 : asig[isig]) {
                if (shown++ == 8) {
                  mem_r += " …";
                  break;
                }
                mem_r += " '" + sa.cells[i2].key + "'";
              }
              shown = 0;
              for (uint32_t j2 : bsig[isig]) {
                if (shown++ == 8) {
                  mem_i += " …";
                  break;
                }
                mem_i += " '" + (sb.cells[j2].truth.empty() ? sb.cells[j2].key : sb.cells[j2].truth) + "'";
              }
              std::print("    AMBIGUOUS: twin signature EQUAL — ref bucket:{} | impl bucket:{}\n", mem_r, mem_i);
            } else {
              std::print("    ref  SRP:{}\n", items_str(sa, asign.plain.items(r, true)));
              std::print("    ref  ERP:{}\n", items_str(sa, asign.plain.items(r, false)));
              print_diff("SRP", r, j, true);
              print_diff("ERP", r, j, false);
            }
          }
        }
        break;
      }
    }
  }

  auto finish = [&](hhds::Graph* g, State_side& ss, uint32_t& unpaired, uint32_t& ambiguous, std::vector<std::string>& names,
                    std::vector<std::string>& mem_diverged, std::vector<State_decision>& listed, std::string_view side) {
    for (auto& c : ss.cells) {
      if (opts.list_state) {
        using Match = State_decision::Match;
        const auto match = c.t1_pair      ? Match::name
                           : c.t2_pair    ? Match::structure
                           : c.token != 0 ? Match::seeded
                           : c.bank_bit   ? Match::bank_bit
                           : c.lowered    ? Match::lowered
                           : c.clock_gate ? Match::clock_gate
                           : c.ambiguous  ? Match::ambiguous
                           : c.kind_clash ? Match::kind
                                          : Match::none;
        listed.push_back(State_decision{std::string{c.node.get_hier_name()}, c.is_mem, c.token, match});
      }
      if (c.token == 0) {
        const bool ref = side == "ref";
        if (c.clock_gate) {
          ++(ref ? st.a_clock_gates : st.b_clock_gates);
        } else if (c.lowered) {
          ++(ref ? st.a_lowered_mems : st.b_lowered_mems);
        } else if (!c.bank_bit) {
          ++(ref ? st.a_other : st.b_other);
        }
        ++unpaired;
        ambiguous += c.ambiguous ? 1 : 0;
        // A memory with a GENUINE mismatch (kind/init clash or no counterpart —
        // not mere symmetric ambiguity, which is occurrence-safe) must not be
        // force-collapsed by lec: its correspondence diverges. See the LEC diverged-use guard.
        if (c.is_mem && !c.ambiguous) {
          mem_diverged.push_back(std::string(c.node.get_hier_name()));
        }
        if (opts.state_pairing) {
          names.push_back(c.node.get_hier_name() + (c.ambiguous ? " (ambiguous)" : c.kind_clash ? " (kind/init mismatch)" : " (no full match)"));
        }
      }
      if (opts.dump_state) {
        std::print("semdiff[state]: {} '{}' {}{} {}\n", side, g->get_name(), c.truth.empty() ? c.key : c.truth, c.truth.empty() ? "" : " (noised)",
                   c.t1_pair && c.name_partial         ? "name(projected)"
                   : c.t1_pair && c.name_reconstructed ? "name(reconstructed)"
                   : c.t1_pair                         ? "name"
                   : c.t1_group                        ? "name-group"
                   : c.t2_pair                         ? "full"
                   : c.bank_bit                        ? "bank(lowered memory)"
                   : c.lowered                         ? "memory(lowered to registers)"
                   : c.clock_gate                      ? "clock-gate(inserted)"
                   : c.ambiguous                       ? "UNPAIRED(ambiguous)"
                                                       : "UNPAIRED(no-counterpart)");
      }
    }
  };
  finish(ga, sa, st.a_unpaired, st.a_ambiguous, res.a_state_unpaired, res.a_mem_diverged, res.a_cells, "ref");
  finish(gb, sb, st.b_unpaired, st.b_ambiguous, res.b_state_unpaired, res.b_mem_diverged, res.b_cells, "impl");

  // Count coverage in each side's own representation. Reusing the ref's
  // Memory pair count for impl can report 107/104 memories paired when three
  // same-named states are registers on impl. Group leaves just like total.
  const auto coverage = [](const State_side& ss, uint32_t& mems, uint32_t& paired, uint32_t& paired_mems) {
    struct Group {
      bool memory = false;
      bool paired = true;
    };
    absl::flat_hash_map<std::string, Group> groups;
    for (const auto& c : ss.cells) {
      const auto key = c.aggregate_key.empty() ? std::format("physical:{}", c.node.get_debug_nid()) : std::format("aggregate:{}", c.aggregate_key);
      auto& group = groups[key];
      group.memory |= c.is_mem;
      group.paired &= c.token != 0;
    }
    mems = 0;
    for (const auto& [key, group] : groups) {
      mems += group.memory;
      paired += group.paired;
      paired_mems += group.paired && group.memory;
    }
  };
  coverage(sa, st.a_mems, st.a_paired, st.a_paired_mems);
  coverage(sb, st.b_mems, st.b_paired, st.b_paired_mems);
}

// Compare support sets using the matcher's resolved points, never local node
// ids. One token may represent an entire decomposed bus. It cannot justify
// pairing an arbitrary pair of leaves, so the bus is one logical state: one
// source, and one sink whose support is the union over its leaves.
void compare_inputs(const State_side& a, const State_side& b, Input_usage_mode mode, Input_usage& result) {
  const auto index = [](const State_side& side) {
    absl::flat_hash_map<uint64_t, std::vector<uint32_t>> by_token;
    for (uint32_t i = 0; i < side.cells.size(); ++i) {
      if (side.cells[i].token != 0) {
        by_token[side.cells[i].token].push_back(i);
      }
    }
    return by_token;
  };
  const auto ia = index(a);
  const auto ib = index(b);
  const auto paired = [&](uint64_t t) { return ia.contains(t) && ib.contains(t); };
  const auto name = [](const State_cell& c) {
    const auto& label = c.physical_key.empty() ? c.key : c.physical_key;
    return std::string(c.is_mem ? "mem:" : "state:") + (label.starts_with("n:") ? label.substr(2) : label);
  };
  // A decomposed bus is named after the bus, not after whichever leaf came first.
  const auto state_name = [&](const auto& by_token, const State_cell& c) {
    if (by_token.at(c.token).size() > 1 && !c.aggregate_key.empty()) {
      return std::string(c.is_mem ? "mem:" : "state:") + c.aggregate_key;
    }
    return name(c);
  };
  // Distinct key spaces for state, IO and positional IO. A source without a
  // unique partner stays on its own side, even if a name happens to coincide.
  using Key = std::pair<char, uint64_t>;
  const auto sources = [&](const State_side& side, const auto& by_token, const auto& cells, const auto& inputs, char unpaired) {
    std::map<Key, std::string> set;
    for (auto i : cells) {
      const auto& c = side.cells[i];
      if (paired(c.token)) {
        set.emplace(Key{'s', c.token}, state_name(by_token, c));
      } else {
        set.emplace(Key{unpaired, i}, "unpaired:" + name(c));
      }
    }
    for (auto t : inputs) {
      auto id = side.input_ids.find(t);
      auto key = id == side.input_ids.end() ? Key{'i', t} : Key{'p', id->second};
      if (side.ambiguous_ins.contains(t)) {
        key = Key{static_cast<char>(std::toupper(unpaired)), t};
      }
      set.emplace(key, side.label.at(t));
    }
    return set;
  };
  const auto compare = [&](std::string an, std::string bn, const auto& as, const auto& bs) {
    ++result.compared;
    Cone_inputs row;
    for (const auto& [key, label] : as) {
      if (auto it = bs.find(key); it == bs.end()) {
        row.a_only.push_back(label);
      } else if (mode == Input_usage_mode::all) {
        row.shared.emplace_back(label, it->second);
      }
    }
    for (const auto& [key, label] : bs) {
      if (!as.contains(key)) {
        row.b_only.push_back(label);
      }
    }
    if (!row.a_only.empty() || !row.b_only.empty()) {
      ++result.changed;
    } else if (mode != Input_usage_mode::all) {
      return;
    }
    row.a_sink = std::move(an);
    row.b_sink = std::move(bn);
    std::sort(row.a_only.begin(), row.a_only.end());
    std::sort(row.b_only.begin(), row.b_only.end());
    std::sort(row.shared.begin(), row.shared.end());
    result.cones.push_back(std::move(row));
  };
  const auto support = [](const State_side& side, const std::vector<uint32_t>& leaves) {
    Support sup;
    for (auto i : leaves) {
      const auto& c = side.cells[i];
      sup.cells.insert(sup.cells.end(), c.preds.begin(), c.preds.end());
      sup.ins.insert(sup.ins.end(), c.in_anchors.begin(), c.in_anchors.end());
    }
    return sup;
  };
  for (uint32_t i = 0; i < a.cells.size(); ++i) {
    const auto& ca = a.cells[i];
    if (!paired(ca.token) || ia.at(ca.token).front() != i) {
      continue;
    }
    const auto& cb = b.cells[ib.at(ca.token).front()];
    const auto sup_a = support(a, ia.at(ca.token));
    const auto sup_b = support(b, ib.at(ca.token));
    compare(state_name(ia, ca), state_name(ib, cb), sources(a, ia, sup_a.cells, sup_a.ins, 'a'), sources(b, ib, sup_b.cells, sup_b.ins, 'b'));
  }
  for (const auto& [key, sa] : a.outputs) {
    if (auto it = b.outputs.find(key); it != b.outputs.end()) {
      const auto& sb = it->second;
      compare(key, key, sources(a, ia, sa.cells, sa.ins, 'a'), sources(b, ib, sb.cells, sb.ins, 'b'));
    }
  }
  std::sort(result.cones.begin(), result.cones.end(), [](const auto& x, const auto& y) {
    return std::tie(x.a_sink, x.b_sink) < std::tie(y.a_sink, y.b_sink);
  });
}

// Per-side analysis: forward/backward signatures + node order.
struct Side {
  hhds::Graph* g = nullptr;
  bool matching_io_names = true;
  bool blackbox_subs = false;
  bool edge_signs = false;
  std::vector<hhds::Node_class> order;  // forward_class order
  // Identity Get_mask nodes are representation-only boundaries. They are not
  // members of the structural node bijection; signatures walk through them.
  std::vector<hhds::Node_class> transparent;
  absl::flat_hash_map<hhds::Class_index, uint64_t> fsig;  // forward signature
  absl::flat_hash_map<hhds::Class_index, uint64_t> bsig;  // backward signature
  absl::flat_hash_set<uint64_t> fvals;                    // fsig value set
  absl::flat_hash_set<uint64_t> bvals;                    // bsig value set
};

// A Get_mask is transparent only when its CONSTANT mask selects exactly every
// bit of the value pin's DECLARED width, in order, and the result declares the
// same width. This is deliberately based on pin metadata plus the literal mask
// -- never on inferred ranges. A widening/narrowing result or wider, narrower,
// shifted, sparse, unknown, or dynamic mask is real logic and must remain in
// the correspondence graph.
std::optional<hhds::Pin_class> identity_get_mask_input(const hhds::Node_class& node) {
  if (gu::type_op_of(node) != Ntype_op::Get_mask) {
    return std::nullopt;
  }
  const auto a = gu::get_driver_of_sink_name(node, "a");
  const auto window = gu::bit_range(node);
  const int bits = gu::bits_of(a);
  if (a.is_invalid() || bits <= 0 || node_out_bits(node) != bits || !window || window->first != 0 || window->second != bits) {
    return std::nullopt;
  }
  return a;
}

hhds::Pin_class skip_identity_get_masks(hhds::Pin_class pin) {
  for (int hops = 0; hops < 64 && !pin.is_invalid() && !gu::is_graph_input_pin(pin) && !pin.is_const(); ++hops) {
    auto input = identity_get_mask_input(pin.get_master_node());
    if (!input) {
      break;
    }
    pin = *input;
  }
  return pin;
}

// Follow an outgoing edge through any identity Get_mask value inputs. The
// returned sinks are the real structural consumers used by the backward
// signature. A small hop cap is fail-closed: on malformed/cyclic wrapper
// topology the unresolved Get_mask sink remains and the match declines.
void collect_structural_sinks(const hhds::Pin_class& sink, std::vector<hhds::Pin_class>& out, int hops = 0) {
  if (sink.is_invalid() || gu::is_graph_output_pin(sink) || hops >= 64) {
    out.push_back(sink);
    return;
  }
  auto node = sink.get_master_node();
  auto input = identity_get_mask_input(node);
  if (!input || sink.get_port_id() != Ntype::get_sink_pid(Ntype_op::Get_mask, "a")) {
    out.push_back(sink);
    return;
  }
  bool any = false;
  for (const auto& e : node.out_edges()) {
    any = true;
    collect_structural_sinks(e.sink, out, hops + 1);
  }
  if (!any) {
    out.push_back(sink);
  }
}

// The sign a reader extends `drv` by. A constant carries its own.
uint64_t edge_sign_key(const hhds::Pin_class& drv, uint64_t h) { return drv.is_const() ? h : hcombine(h, gu::is_unsign(drv) ? hstr("\x01u") : hstr("\x01s")); }

// The forward pass's operand rule, factored out so the compare-point obligation
// below folds operands EXACTLY the way the signatures did. Returns false when the
// driver has no forward signature yet (i.e. it is past a frontier).
//
// The const case is not optional: a constant driver (a CONST_NODE pool pin,
// e.g. a get_mask's mask) is not a forward_class node, so an obligation that
// only consulted fsig would miss a changed constant entirely.
bool resolve_driver(const Side& s, const hhds::Pin_class& drv, uint64_t& out) {
  // An identity Get_mask still restates the sign, so read it before skipping one.
  const auto signed_edge = [&](uint64_t h) { return s.edge_signs ? edge_sign_key(drv, h) : h; };
  auto structural_drv = skip_identity_get_masks(drv);
  if (gu::is_graph_input_pin(structural_drv)) {
    out = signed_edge(hcombine(hstr("\x01in"), s.matching_io_names ? hstr(structural_drv.get_pin_name())
                                                                   : static_cast<uint64_t>(static_cast<uint32_t>(structural_drv.get_port_id()))));
    return true;
  }
  if (structural_drv.is_const()) {
    // A constant operand (a CONST_NODE pool pin, e.g. the one that drives a
    // get_mask's mask) is anchored by value — its CONST_NODE is not a
    // forward_class node, so resolve it here or forward would stall and the
    // node would fall back to a coarser backward (symmetric) match.
    out = hcombine(hstr("\x01const"), hstr(gu::const_of(structural_drv).serialize()));
    return true;
  }
  auto it = s.fsig.find(structural_drv.get_master_node().get_class_index());
  if (it == s.fsig.end()) {
    return false;
  }
  out = signed_edge(hcombine(it->second, static_cast<uint64_t>(static_cast<uint32_t>(structural_drv.get_port_id()))));
  return true;
}

// Fold a compare point's inputs EXACTLY as the forward pass folds a node's, so a
// rewiring between compare points shows up as a differing csig. false = an operand
// had no forward signature, so the obligation is UNDECIDABLE (never "discharged").
bool cut_signature(const Side& s, const hhds::Node_class& node, uint64_t& out) {
  absl::flat_hash_map<int, std::vector<uint64_t>> by_port;
  // A cut point can be a Sub, so this is an arbitrary-node walk: route it
  // through for_each_inp_operand (a compact loop's carry-in keeps both drivers).
  const bool complete = for_each_inp_operand(node, [&](const hhds::Pin_class& sink, const hhds::Pin_class& driver) {
    uint64_t dsig = 0;
    if (!resolve_driver(s, driver, dsig)) {
      return false;
    }
    by_port[Ntype::sink_bank(gu::type_op_of(node), sink.get_port_id())].push_back(dsig);
    return true;
  });
  if (!complete) {
    return false;
  }
  out = fold_operands(node_kind_key(node), by_port);
  return true;
}

// The forward-pass kind of a node. A blackboxed anonymous Sub is not a cut
// point, so its interface (port names/widths/signs) must enter its signature
// here: an interface change has to miss, exactly as for a seeded named Sub.
uint64_t forward_kind_key(const Side& s, const hhds::Node_class& node) {
  const uint64_t k = node_kind_key(node);
  return s.blackbox_subs && is_anonymous_sub(node) ? hcombine(k, sub_iface_key(node)) : k;
}

// Only a two-sided comparison needs the sets of candidate matches. Cache
// digests consume the per-node signatures and the traversal order directly.
Side analyze(hhds::Graph* g, const Semdiff_options& opts, const absl::flat_hash_map<hhds::Class_index, uint64_t>* state_seeds = nullptr,
             bool collect_matches = true) {
  Side s;
  s.g = g;
  s.matching_io_names = opts.matching_io_names;
  s.blackbox_subs = opts.blackbox_subs;
  s.edge_signs = opts.edge_signs;

  // Seed persistent state cells (cut points). Type-2 Memory is a combinational
  // array read/update: state pairing does not seed it, so it must propagate
  // operand signatures like any other combinational cell, not become a frontier.
  // With matching_names state cells get a cross-side
  // identity by hierarchical name so structure flows through them in BOTH
  // directions; without it they stay frontiers (a renamed flop => a gap).
  // structural_match may pass explicit seeds instead (state_pairing: tier-2
  // full-match pairs override/extend the name seeds).
  if (state_seeds != nullptr) {
    for (const auto& [ci, seed] : *state_seeds) {
      s.fsig[ci] = seed;
      s.bsig[ci] = seed;
    }
  } else if (opts.matching_names) {
    for (auto node : g->body().nodes(hhds::Node_order::forward)) {
      if (is_persistent_state(node)) {
        uint64_t seed = hcombine(hstr("\x01state"), hstr(state_key(g, node)));
        s.fsig[node.get_class_index()] = seed;
        s.bsig[node.get_class_index()] = seed;
      }
    }
  }

  // A bit-level DAG can contain word-level cycles, leaving some fanins
  // unavailable on the first traversal. Only those nodes need another visit.
  const auto sign_forward = [&](const hhds::Node_class& node) {
    absl::flat_hash_map<int, std::vector<uint64_t>> by_port;
    const auto op = gu::type_op_of(node);
    const bool ready = for_each_inp_operand(node, [&](const hhds::Pin_class& sink, const hhds::Pin_class& driver) {
      uint64_t dsig = 0;
      if (!resolve_driver(s, driver, dsig)) {
        return false;
      }
      by_port[Ntype::sink_bank(op, sink.get_port_id())].push_back(dsig);
      return true;
    });
    if (ready) {
      const auto h = fold_operands(forward_kind_key(s, node), by_port);
      s.fsig.emplace(node.get_class_index(), h);
      if (collect_matches) {
        s.fvals.insert(h);
      }
    }
    return ready;
  };
  std::vector<hhds::Node_class> pending;
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    if (identity_get_mask_input(node)) {
      if (collect_matches) {
        s.transparent.push_back(node);
      }
      continue;
    }
    s.order.push_back(node);
    if (auto seeded = s.fsig.find(node.get_class_index()); seeded != s.fsig.end()) {
      if (collect_matches) {
        s.fvals.insert(seeded->second);
      }
    } else if (!is_persistent_state(node) && !sign_forward(node)) {
      pending.push_back(node);
    }
  }

  // Preserve forward order on each sweep. Each successful sweep removes
  // at least one node. A genuine loop stops when no signature can be added.
  while (!pending.empty() && std::erase_if(pending, sign_forward) != 0) {
  }

  // ---- Backward pass: outputs -> inputs (reverse topological). A node is ready
  // when every fanout signal already has a backward signature.
  std::vector<hhds::Pin_class> structural_sinks;
  for (auto it = s.order.rbegin(); it != s.order.rend(); ++it) {
    auto node = *it;
    auto ci = node.get_class_index();

    if (auto seeded = s.bsig.find(ci); seeded != s.bsig.end()) {
      if (collect_matches) {
        s.bvals.insert(seeded->second);
      }
      continue;
    }
    if (is_persistent_state(node)) {
      continue;  // unseeded state cell => backward frontier
    }

    bool ready = true;
    bool any = false;
    absl::flat_hash_map<int, std::vector<uint64_t>> by_port;
    structural_sinks.clear();
    for (const auto& e : node.out_edges()) {
      collect_structural_sinks(e.sink, structural_sinks);
    }
    for (const auto& snk : structural_sinks) {
      any = true;
      uint64_t usig;
      if (gu::is_graph_output_pin(snk)) {
        usig = hcombine(hstr("\x01out"), hstr(snk.get_pin_name()));
      } else {
        auto it2 = s.bsig.find(snk.get_master_node().get_class_index());
        if (it2 == s.bsig.end()) {
          ready = false;
          break;
        }
        usig = hcombine(it2->second, static_cast<uint64_t>(static_cast<uint32_t>(Ntype::sink_bank(gu::type_op_of(snk.get_master_node()), snk.get_port_id()))));
      }
      by_port[Ntype::sink_bank(gu::type_op_of(snk.get_master_node()), snk.get_port_id())].push_back(usig);
    }
    if (!ready || !any) {
      continue;  // a dead node or one past a frontier has no backward signature
    }
    uint64_t h = fold_operands(node_kind_key(node), by_port);
    s.bsig[ci] = h;
    if (collect_matches) {
      s.bvals.insert(h);
    }
  }

  return s;
}

// The match class of a node: the (tag, value) pair that keys its cross-side id,
// so corresponding nodes — and a structurally identical symmetric set — collapse
// onto one id.
//
// Forward is AUTHORITATIVE: when forward-from-inputs reached a node (it has a
// forward signature) it has decided the node's identity from its input cone. If
// that signature has a counterpart on the other side it is a forward match;
// otherwise the node is genuinely distinct and backward must NOT rescue it (a
// backward symmetric group would otherwise re-merge two inputs forward just told
// apart, hiding the difference). Backward only fills in nodes PAST the forward
// frontier — the ones forward never reached (no forward signature).
using Classkey = std::pair<char, uint64_t>;

std::optional<Classkey> class_of(const Side& side, hhds::Class_index ci, const absl::flat_hash_set<uint64_t>& fcommon,
                                 const absl::flat_hash_set<uint64_t>& bcommon) {
  if (auto it = side.fsig.find(ci); it != side.fsig.end()) {
    return fcommon.contains(it->second) ? std::optional<Classkey>{Classkey{'F', it->second}} : std::nullopt;
  }
  if (auto it = side.bsig.find(ci); it != side.bsig.end() && bcommon.contains(it->second)) {
    return Classkey{'B', it->second};
  }
  return std::nullopt;
}

// Stamp `id` on the node and each of its distinct driver (output) pins.
void stamp(const hhds::Node_class& node, uint32_t id) {
  gu::set_match(node, id);
  // out_sorted_pins() yields each CONNECTED driver pin exactly once, which is
  // literally what this wanted: out_edges() repeated a driver once per sink and
  // the seen-set existed only to undo that.
  for (const auto& drv : node.out_sorted_pins()) {
    gu::set_match(drv, id);
  }
}

// Shared front half of a structural compare: seed state cells, analyze both
// sides, and discharge the compare-point obligations. Fills `sa`, `sb`, and every
// `res` field the obligations and state pairing produce. The caller then either
// stamps + counts (structural_match) or checks the bijection cheaply
// (structural_identical) -- both run byte-identical analysis this way.
void build_sides(hhds::Graph* a, hhds::Graph* b, const Semdiff_options& opts, Side& sa, Side& sb, Match_result& res) {
  // The compare-point identity of every SEEDED state cell is the seed itself:
  // the one cross-side identity the forward/backward signatures were built on.
  // Keying its obligation by anything else lets the two disagree. That is the
  // hole cut_point_key left open: it is the RAW state_key, while the seed
  // can come from a reconstructed bus name (`g.l` renamed `n:g`), a
  // physical-name bridge, a tier-2 pair or a caller seed. Such a pair matched
  // through the shared seed, but its two obligations (`n:g` / `n:g.l`) were
  // each one-sided and skipped. So swapped dins, or a different reset or
  // initial constant, stayed invisible, and lec's no-solver skip PROVED it.
  // `label` is diagnostics only (cut_violations).
  struct Cut_id {
    std::string key;
    std::string label;
  };
  using Cut_id_map = absl::flat_hash_map<hhds::Class_index, Cut_id>;
  Cut_id_map cut_ids_a, cut_ids_b;
  if (opts.matching_names || opts.state_pairing || opts.input_usage != Input_usage_mode::off) {
    // Tier-1 (name) + tier-2 (full-match) state pairing first; the resolved
    // tokens seed the structural analysis so structure flows through paired
    // state in both directions. One-sided-key cells keep the plain name seed
    // under matching_names (bit-for-bit the pre-state_pairing behavior).
    State_side ssa = collect_state(a, opts, false);
    State_side ssb = collect_state(b, opts, true);
    collect_support(a, ssa, opts);
    collect_support(b, ssb, opts);
    pair_state(a, b, ssa, ssb, opts, res);
    if (opts.input_usage != Input_usage_mode::off) {
      if (!ssa.sub_cuts.empty()) {
        collect_support(a, ssa, opts, true);
      }
      if (!ssb.sub_cuts.empty()) {
        collect_support(b, ssb, opts, true);
      }
      compare_inputs(ssa, ssb, opts.input_usage, res.input_usage);
    }
    using Seed_map = absl::flat_hash_map<hhds::Class_index, uint64_t>;
    Seed_map seeds_a, seeds_b;
    // input_usage alone pairs state for its report only: it must not seed the match.
    const bool seed_state = opts.matching_names || opts.state_pairing;
    auto build_seeds = [&](State_side& ss, Seed_map& seeds, Cut_id_map& cut_ids) {
      for (auto& c : ss.cells) {
        uint64_t s = c.token;
        if (s == 0 && opts.matching_names) {
          s = hcombine(hstr("\x01state"), hstr(c.key));
        }
        if (seed_state && s != 0) {
          seeds.emplace(c.node.get_class_index(), s);
          std::string label = c.key;
          if (!c.physical_key.empty() && c.physical_key != c.key) {
            label += std::format(" [{}]", c.physical_key);
          }
          cut_ids.emplace(c.node.get_class_index(), Cut_id{std::format("s:{:016x}", s), std::move(label)});
        }
      }
    };
    build_seeds(ssa, seeds_a, cut_ids_a);
    build_seeds(ssb, seeds_b, cut_ids_b);
    // Cut Subs get the same treatment as a Flop: a name seed so structure flows
    // through the hoisted instance in BOTH directions. They are seeded HERE rather
    // than routed through collect_state/pair_state on purpose — that path feeds the
    // tier-2 SRP/ERP signatures, State_stats (`--stats` would count instances as
    // "registers"), and the full_pairs/seed_pairs counters pass/lec keys its
    // no-solver skip on. node_out_bits is also edge-order dependent on a
    // multi-output Sub. Gated on matching_names: without names there is nothing to
    // seed a Sub with, and today's behavior is preserved bit-for-bit.
    if (opts.matching_names) {
      auto seed_cut_subs = [&](hhds::Graph* g, absl::flat_hash_map<hhds::Class_index, uint64_t>& seeds) {
        for (auto node : g->body().nodes(hhds::Node_order::forward)) {
          if (gu::type_op_of(node) != Ntype_op::Sub) {
            continue;
          }
          // loop_break Subs are always cut points; blackbox_subs makes EVERY Sub
          // one (incremental region reuse -- see is_cut).
          if (!is_cut(node, opts.blackbox_subs)) {
            continue;
          }
          uint64_t seed = hcombine(hstr("\x01sub"), hstr(cut_point_key(g, node)));
          if (opts.blackbox_subs) {
            // The two blackbox Subs must share an IDENTICAL interface: same def
            // AND every port's name/id/width/sign. An interface change (a resized
            // or added/removed/renamed port) invalidates the parent's wiring to
            // the child, so it MUST break the seed here and miss -- blackboxing
            // hides the child's body, never its boundary.
            if (auto io = node.get_subnode_io()) {
              // Def identity by NAME, not get_subnode_gid(): a body-less pre-body
              // decl is assigned a CREATION-ORDER gid that drifts across recompiles
              // (it poisoned every downstream fold -> cut_violated cascade). The
              // name is content-stable. IO folded order-INDEPENDENTLY (XOR): decl
              // iteration order is not guaranteed stable and each port already
              // carries its own port_id, so the XOR is a faithful set signature.
              seed = hcombine(seed, hstr(io->get_name()));
              uint64_t io_acc = 0;
              auto fold_decls = [&](const auto& decls, uint64_t tag) {
                for (const auto& p : decls) {
                  // Key each port by its declared NAME, never its port_id: a
                  // port_id is a node-id-like handle the cache round-trip
                  // (copy_from/save/load) can reassign, so the cached and fresh
                  // pre-bodies would disagree on an unchanged region. The name is
                  // content-stable and already unique, so it is the faithful (and
                  // round-trip-safe) port identity. XOR => order-independent.
                  uint64_t ph = hcombine(tag, hstr(p.name));
                  ph = hcombine(ph, static_cast<uint64_t>(p.bits));
                  ph = hcombine(ph, p.unsign ? 1ULL : 2ULL);
                  io_acc ^= ph;
                }
              };
              fold_decls(io->get_input_pin_decls(), hstr("\x01i"));
              fold_decls(io->get_output_pin_decls(), hstr("\x01o"));
              seed = hcombine(seed, io_acc);
            }
          }
          seeds.emplace(node.get_class_index(), seed);
        }
      };
      seed_cut_subs(a, seeds_a);
      seed_cut_subs(b, seeds_b);
    }
    sa = analyze(a, opts, &seeds_a);
    sb = analyze(b, opts, &seeds_b);
  } else {
    sa = analyze(a, opts);
    sb = analyze(b, opts);
  }

  // ---- Compare-point obligations ------------------------------------------
  // The node-set bijection below cannot see a rewiring BETWEEN compare points: a
  // cut point's fsig is its name seed and never folds its din, and class_of is
  // forward-authoritative so the bsig that WOULD differ is discarded. Fold each
  // compare point's inputs with the forward pass's own operand rule and compare
  // the two sides PAIRWISE (strictly stronger than fcommon set membership).
  //
  // A SEEDED state cell is keyed by its seed (cut_ids_*, see the top of this
  // function), so the obligation always pairs exactly the two cells the
  // signatures treated as one, whatever tier or name bridge chose them. A seed
  // shared by several cells on one side (an aggregate's leaves, a colliding
  // name) is undecidable below, never "first one wins". Only an unseeded cut
  // (a Sub, a combinational-array Memory, state with no name identity) keeps
  // cut_point_key.
  {
    using Csig_map = absl::flat_hash_map<std::string, uint64_t>;
    using Key_set = absl::flat_hash_set<std::string>;
    using Label_map = absl::flat_hash_map<std::string, std::string>;
    Csig_map ka, kb;   // compare point -> csig
    Key_set ua, ub;    // ... or "undecidable"
    Label_map la, lb;  // seed key -> state label (diagnostics)
    auto collect_cuts = [&](const Side& s, const Cut_id_map& cut_ids, Csig_map& k, Key_set& u, Label_map& labels) {
      // A key seen twice on one side (two state cells normalizing to one
      // logical name, two anonymous instances of one def, ...) cannot be paired
      // by name: keeping only the first obligation would silently drop the
      // other, so the key becomes undecidable instead.
      auto add = [&](const std::string& key, bool known, uint64_t sig) {
        if (known && !u.contains(key) && k.emplace(key, sig).second) {
          return;
        }
        k.erase(key);
        u.insert(key);
      };
      for (const auto& node : s.order) {
        if (!is_cut(node, opts.blackbox_subs)) {
          continue;
        }
        uint64_t csig = 0;
        std::string key;
        if (auto id = cut_ids.find(node.get_class_index()); id != cut_ids.end()) {
          key = id->second.key;
          labels.try_emplace(key, id->second.label);
        } else {
          key = cut_point_key(s.g, node);
        }
        bool known = cut_signature(s, node, csig);  // false: an operand had no fsig, NEVER dischargeable
        add(key, known, csig);
      }
      // Graph outputs are compare points too — a swapped output perturbs only the
      // (discarded) backward signature, so the node set alone cannot see it.
      auto onode = s.g->get_output_node();
      if (!onode.is_invalid()) {
        // The body's OUTPUT node -- never a compact-loop Sub -- so the pin walk
        // is exact: one output port, one sink pin, one driver.
        for (const auto& sink : onode.inp_sorted_pins()) {
          auto key = s.matching_io_names ? "o:" + std::string(gu::pin_name_of(sink)) : "p:" + std::to_string(static_cast<uint32_t>(sink.get_port_id()));
          uint64_t dsig = 0;
          bool known = resolve_driver(s, sink.get_driver_pin(), dsig);
          add(key, known, dsig);
        }
      }
    };
    collect_cuts(sa, cut_ids_a, ka, ua, la);
    collect_cuts(sb, cut_ids_b, kb, ub, lb);

    for (const auto& [key, va] : ka) {
      if (ub.contains(key)) {
        ++res.cut_obligations;
        ++res.cut_unknown;
        continue;
      }
      auto it = kb.find(key);
      if (it == kb.end()) {
        continue;  // one-sided compare point: the node-set diff already reports it
      }
      ++res.cut_obligations;
      if (it->second == va) {
        ++res.cut_discharged;
      } else {
        ++res.cut_violated;
        auto ia = la.find(key);
        auto ib = lb.find(key);
        if (ia == la.end() || ib == lb.end()) {
          res.cut_violations.push_back(key);
        } else if (ia->second == ib->second) {
          res.cut_violations.push_back(ia->second);
        } else {
          res.cut_violations.push_back(std::format("{} <-> {}", ia->second, ib->second));
        }
      }
    }
    for (const auto& key : ua) {
      if (kb.contains(key) || ub.contains(key)) {
        ++res.cut_obligations;
        ++res.cut_unknown;  // ref side undecidable but the point exists on both
      }
    }
  }
}

// Signatures present on BOTH sides are matchable.
void common_values(const Side& sa, const Side& sb, absl::flat_hash_set<uint64_t>& fcommon, absl::flat_hash_set<uint64_t>& bcommon) {
  for (uint64_t v : sa.fvals) {
    if (sb.fvals.contains(v)) {
      fcommon.insert(v);
    }
  }
  for (uint64_t v : sa.bvals) {
    if (sb.bvals.contains(v)) {
      bcommon.insert(v);
    }
  }
}

}  // namespace

void Input_usage::print(std::string_view definition) const {
  std::print("semdiff[inputs] {}: {} of {} matched cones differ\n", definition, changed, compared);
  for (const auto& cone : cones) {
    std::print("  {} <-> {}\n", cone.a_sink, cone.b_sink);
    for (const auto& s : cone.a_only) {
      std::print("    ref-only {}\n", s);
    }
    for (const auto& s : cone.b_only) {
      std::print("    impl-only {}\n", s);
    }
    for (const auto& [a, b] : cone.shared) {
      std::print("    shared {} <-> {}\n", a, b);
    }
  }
}

bool is_persistent_state(const hhds::Node_class& node) {
  const auto op = gu::type_op_of(node);
  if (op != Ntype_op::Memory) {
    return op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch;
  }
  auto type = gu::get_driver_of_sink_name(node, "type");
  if (type.is_const()) {
    const auto& value = gu::const_of(type);
    if (value.is_just_i64() && value.to_just_i64() == 2) {
      return false;
    }
  }
  return true;
}

Match_result structural_match(hhds::Graph* a, hhds::Graph* b, const Semdiff_options& opts) {
  Match_result res;
  if (a == nullptr || b == nullptr) {
    return res;
  }
  Side sa, sb;
  build_sides(a, b, opts, sa, sb, res);

  absl::flat_hash_set<uint64_t> fcommon, bcommon;
  common_values(sa, sb, fcommon, bcommon);

  // Assign ids in a's forward_class order (deterministic); b reuses the map, so
  // a class shared across the two graphs lands on the same id on both sides.
  absl::flat_hash_map<Classkey, uint32_t> class2id;
  uint32_t next_id = 1;
  auto assign = [&](Side& side, uint32_t& matched, uint32_t& unmatched) {
    const auto replicas = gu::placed_replica_sources(*side.g);
    for (const auto& node : side.order) {
      const auto source = replicas.find(node.get_debug_nid());
      const auto ck = class_of(side, source == replicas.end() ? node.get_class_index() : source->second.get_class_index(), fcommon, bcommon);
      uint32_t id = 0;
      if (ck) {
        auto [it, inserted] = class2id.try_emplace(*ck, next_id);
        if (inserted) {
          ++next_id;
        }
        id = it->second;
        ++matched;
      } else {
        ++unmatched;
      }
      if (opts.stamp_matches) {
        stamp(node, id);
      }
    }
  };
  assign(sa, res.a_matched, res.a_unmatched);
  assign(sb, res.b_matched, res.b_unmatched);
  // Surface a transparent wrapper as part of its matched consumer region when
  // possible. It is intentionally not counted as a matched node (there is no
  // node counterpart on the other side), but leaving a stale/zero mark in a
  // stamped diff would misleadingly present the cancelled boundary artifact as
  // unique logic.
  auto stamp_transparent = [](Side& side) {
    for (const auto& node : side.transparent) {
      uint32_t id = 0;
      for (const auto& edge : node.out_edges()) {
        std::vector<hhds::Pin_class> sinks;
        collect_structural_sinks(edge.sink, sinks);
        for (const auto& sink : sinks) {
          if (sink.is_invalid() || gu::is_graph_output_pin(sink)) {
            continue;
          }
          id = gu::match_of(sink.get_master_node());
          if (id != 0) {
            break;
          }
        }
        if (id != 0) {
          break;
        }
      }
      stamp(node, id);
    }
  };
  if (opts.stamp_matches) {
    stamp_transparent(sa);
    stamp_transparent(sb);
  }
  res.regions = next_id - 1;

  // id_granularity=region: union ids that are adjacent through a matched edge in
  // `a`, then renumber. Ids are shared across sides, so the remap applies to b
  // too — re-stamp both graphs by reading back the pair id.
  if (opts.stamp_matches && opts.id_granularity == "region" && res.regions > 0) {
    std::vector<uint32_t> uf(res.regions + 1);
    for (uint32_t i = 0; i <= res.regions; ++i) {
      uf[i] = i;
    }
    std::function<uint32_t(uint32_t)> find = [&](uint32_t x) {
      while (uf[x] != x) {
        uf[x] = uf[uf[x]];
        x = uf[x];
      }
      return x;
    };
    auto uni = [&](uint32_t x, uint32_t y) {
      x = find(x);
      y = find(y);
      if (x != y) {
        uf[std::max(x, y)] = std::min(x, y);
      }
    };
    for (auto node : a->body().nodes(hhds::Node_order::forward)) {
      uint32_t u = gu::match_of(node);
      if (u == 0) {
        continue;
      }
      for (const auto& e : node.out_edges()) {
        if (gu::is_graph_output_pin(e.sink)) {
          continue;
        }
        uint32_t v = gu::match_of(e.sink.get_master_node());
        if (v != 0) {
          uni(u, v);
        }
      }
    }
    absl::flat_hash_map<uint32_t, uint32_t> root2region;
    uint32_t next_region = 1;
    auto region_of = [&](uint32_t id) -> uint32_t {
      uint32_t r = find(id);
      auto [it, inserted] = root2region.try_emplace(r, next_region);
      if (inserted) {
        ++next_region;
      }
      return it->second;
    };
    for (hhds::Graph* g : {a, b}) {
      for (auto node : g->body().nodes(hhds::Node_order::forward)) {
        uint32_t id = gu::match_of(node);
        if (id != 0) {
          stamp(node, region_of(id));
        }
      }
    }
    res.regions = next_region - 1;
  }

  uint32_t total = res.a_matched + res.a_unmatched + res.b_matched + res.b_unmatched;
  res.similarity = total == 0 ? 1.0 : static_cast<double>(res.a_matched + res.b_matched) / static_cast<double>(total);

  if (opts.verbose) {
    std::print("semdiff: ref {}/{} matched, impl {}/{} matched, {} regions, similarity {:.3f}\n", res.a_matched, res.a_matched + res.a_unmatched, res.b_matched,
               res.b_matched + res.b_unmatched, res.regions, res.similarity);
  }
  return res;
}

bool structural_identical(hhds::Graph* a, hhds::Graph* b, const Semdiff_options& opts) {
  if (a == nullptr || b == nullptr) {
    return false;
  }
  Side sa, sb;
  Match_result res;
  build_sides(a, b, opts, sa, sb, res);  // fills cut_* and the state pair counts

  absl::flat_hash_set<uint64_t> fcommon, bcommon;
  common_values(sa, sb, fcommon, bcommon);

  // A combinational feedback cone can leave a compare point without a forward
  // signature. That is an inconclusive fast match, not a difference. The exact
  // parallel traversal is still a structural proof (a checked node/edge
  // bijection), so use it only for this cut_unknown case. Real violated cuts,
  // ordinary orphan nodes, and empty graphs retain the fast path's refusal.
  auto resolve_unknown = [&]() {
    const bool inconclusive = res.cut_unknown != 0 || opts.exact_fallback;
    const bool has_fast_obligation = !sa.order.empty() && !sb.order.empty();
    return inconclusive && res.cut_violated == 0 && (has_fast_obligation || opts.exact_fallback) && structural_equivalent_traversal(a, b, opts);
  };

  // Node-set bijection: every node on BOTH sides must have a cross-side class.
  // The first orphan proves a difference -- record it and stop (no stamping, no
  // stats). The final verdict routes through is_structural_identity so this path
  // and lec's skip share ONE predicate and can never drift.
  for (const Side* s : {&sa, &sb}) {
    for (const auto& node : s->order) {
      if (!class_of(*s, node.get_class_index(), fcommon, bcommon)) {
        res.a_unmatched = 1;  // at least one orphan; the predicate only needs != 0
        return resolve_unknown();
      }
    }
  }
  // Reaching here IS the bijection: every node on both sides found a cross-side
  // class. The shared predicate also requires the match to be non-empty (an empty
  // match proves nothing), so report the one stat the completed bijection
  // implies -- the fast path builds no other stats, and leaving these at 0 would
  // make every identical pair read as "empty".
  res.a_matched = static_cast<uint32_t>(sa.order.size());
  res.b_matched = static_cast<uint32_t>(sb.order.size());
  return is_structural_identity(res) || resolve_unknown();
}

// ===========================================================================
// Exact parallel-traversal equivalence -- the verify-on-inconclusive fallback.
// ---------------------------------------------------------------------------
// structural_identical()'s forward signing STALLS on a genuine combinational
// loop (mux feedback): the loop cone never gets a forward signature, so its
// compare-point obligations stay `cut_unknown` and the region is conservatively
// refused. When the two pre-bodies are in fact identical (a comment-only edit)
// that refusal is a FALSE MISS. This proves equivalence without a signature: it
// builds a real node BIJECTION by walking a and b in lockstep from their named
// sources (graph inputs, cut-point outputs, constants), then VERIFIES that every
// edge maps consistently under it. A traversal bijection is exact -- unlike a
// hash it cannot false-positive -- and a visited set makes the cycle a non-issue.
//
// Cut model matches structural_identical: state cells are always cut points, and
// (blackbox_subs) every Sub is one too -- its outputs are seeded sources, its
// inputs are compare-point obligations, keyed on the Sub's IO wiring (name/width/
// sign, never node ids). So a child-body edit does not break the parent while a
// child-interface change does, exactly as the signature path.
//
// DISCOVERY (may pick a wrong pairing under symmetry -- that only costs a false
// MISS) then VERIFY (the sole soundness guarantee -- an exact edge check that
// admits a reuse only for a genuine isomorphism).
namespace {

// The a<->b node bijection carried through the traversal.
using Bimap = absl::flat_hash_map<hhds::Class_index, hhds::Class_index>;

// The a-space canonical id of a PAIRED driver's master node: on the a side the
// node's own class index, on the b side the a-node it pairs with (via ba). So a
// descriptor built from either side references the SAME id space and the two are
// directly comparable. Returns false when the driver's node is not (yet) paired
// -- checked SYMMETRICALLY (ab for a, ba for b), so an unpaired fanin folds a
// frontier on both sides rather than resolving on one and stranding the other.
bool traversal_pairid(const hhds::Node_class& dm, bool a_side, const Bimap& ab, const Bimap& ba, uint64_t& out) {
  if (a_side) {
    if (!ab.contains(dm.get_class_index())) {
      return false;
    }
    out = static_cast<uint64_t>(dm.get_class_index().value);
    return true;
  }
  auto it = ba.find(dm.get_class_index());
  if (it == ba.end()) {
    return false;
  }
  out = static_cast<uint64_t>(it->second.value);
  return true;
}

// A driver's cross-side descriptor, canonicalized to a-space: a graph input by
// NAME, a constant by VALUE, any other node output by (a-space pair id, driver
// port) -- port by NAME for a Sub (round-trip-stable), by port_id otherwise
// (Ntype-fixed). `resolved` is false when the driver's node has no pairing yet
// (a discovery frontier); verify treats that as a mismatch, discovery as "?".
uint64_t driver_desc(const hhds::Pin_class& drv, bool a_side, const Bimap& ab, const Bimap& ba, bool& resolved) {
  resolved = true;
  if (gu::is_graph_input_pin(drv)) {
    return hcombine(hstr("\x01I"), hstr(drv.get_pin_name()));
  }
  if (drv.is_const()) {
    return hcombine(hstr("\x01C"), hstr(gu::const_of(drv).serialize()));
  }
  auto dm = drv.get_master_node();
  uint64_t pid;
  if (!traversal_pairid(dm, a_side, ab, ba, pid)) {
    resolved = false;
    return 0;
  }
  uint64_t h = hcombine(hstr("\x01N"), pid);
  if (gu::type_op_of(dm) == Ntype_op::Sub) {
    h = hcombine(h, hstr(drv.get_pin_name()));  // named output port
  } else {
    h = hcombine(h, static_cast<uint64_t>(static_cast<uint32_t>(drv.get_port_id())));
  }
  return h;
}

// One input operand's descriptor: the sink port (by NAME on a Sub, else port_id)
// combined with the driver descriptor. `ok` is cleared when the driver is
// unresolved (verify: mismatch). Takes the two pins rather than an Edge_class:
// every caller now walks sorted sink pins and the drivers of each, so the
// (sink, driver) pair IS the operand, one-driver sink and two-driver compact
// loop carry-in alike.
uint64_t operand_desc(const hhds::Pin_class& sink, const hhds::Pin_class& driver, bool sink_is_sub, bool a_side, const Bimap& ab, const Bimap& ba, bool signs,
                      bool& ok) {
  uint64_t sink_port = sink_is_sub ? hstr(sink.get_pin_name()) : static_cast<uint64_t>(static_cast<uint32_t>(sink.get_port_id()));
  bool resolved;
  uint64_t d = driver_desc(driver, a_side, ab, ba, resolved);
  ok = resolved;
  return hcombine(sink_port, signs ? edge_sign_key(driver, d) : d);
}

// The multiset of a node's input-edge descriptors (sorted), a-space canonical.
// `ok` is cleared if any driver is unresolved.
std::vector<uint64_t> input_descs(const hhds::Node_class& node, bool a_side, const Bimap& ab, const Bimap& ba, bool signs, bool& ok) {
  ok = true;
  bool sink_sub = gu::type_op_of(node) == Ntype_op::Sub;
  std::vector<uint64_t> v;
  for_each_inp_operand(node, [&](const hhds::Pin_class& sink, const hhds::Pin_class& driver) {
    bool eok;
    v.push_back(operand_desc(sink, driver, sink_sub, a_side, ab, ba, signs, eok));
    ok = ok && eok;
    return true;
  });
  std::sort(v.begin(), v.end());
  return v;
}

}  // namespace

namespace {

// HASH-CONSED, not digested. `Term_id` equality IS structural equality.
//
// This comparison is the DECIDING gate: `folded_loop_identical` compares two
// vectors of these, and a match flows straight to a definitive cached Proven
// (lhd/lhd_kernel_formal.cpp) with no solver and no structural re-confirmation.
// A pure digest therefore made a collision a FALSE PROVEN. It used to carry two
// 64-bit lanes to make that unlikely; "unlikely" is not the bar for a proof.
//
// So the term is INTERNED instead. Both sides share one `Term_pool`, and:
//
//   64-bit hhds hash  ->  bucket  ->  Term::operator==  ->  reuse that id
//
// The hash only chooses a bucket. `Term::operator==` is the confirmation and it
// is NOT a hash: it compares the kind, the cell op, the width, the port id, the
// constant's SERIALIZED BYTES, the input pin's NAME, and the child-id vector
// elementwise. By induction -- base cases are real bytes -- equal ids mean
// structurally identical normalized terms. A 64-bit collision costs one failed
// tuple comparison and a fresh id; it can never produce a wrong answer. That is
// exactly the owner's rule: "an alias triggers a traversal to analyze/verify".
//
// `operator==` is O(arity + |text|), not a subtree walk, because `kids` are
// already-canonical ids. The confirmation runs inside the walk that already
// happens -- there is no second pass.
//
// WHY NOT `&&` THE EXISTING EXACT PROVER: `mixed_loop_structural_identity`
// (lhd_kernel_formal.cpp) copies the whole library into private scratch,
// materializes occurrences, inlines per lifted instance and runs Cprop -- O(count
// x body) memory and mutation, which is precisely the cost this fold exists to
// avoid. It is an `||` sibling at the call site, not a confirmation. (Whether
// normalization would ALSO prove the flat cases is untested.)
//
// WHAT THIS DOES NOT COVER, unchanged by the collapse:
//   * Interning proves the two virtual expressions are the SAME TERM under this
//     fold's normalization rules. It does NOT prove those rules are
//     value-preserving (that an all-bits Get_mask may cross a Sum at modulus
//     2^W, that a zero seed may vanish). Those are argued in prose below. 128
//     bits never covered it either.
//   * The verdict is committed to the formal vcache under a key made of two
//     Canonical_digests, and replayed with no analysis at all for that def. That
//     key is still an unconfirmed digest; this change does not make the call
//     chain digest-free.
enum class Term_kind : uint8_t { Const, Input, Node, SumMod, Fit };

using Term_id = uint32_t;

struct Term {
  Term_kind kind = Term_kind::Const;
  uint32_t op = 0;                                     // Ntype_op, for Node
  int32_t width = 0;                                   // compare modulus / native width
  int32_t port = 0;                                    // driver port_id (Node); unsign flag (Input)
  std::string text = {};                               // Dlop::serialize() bytes, or the input pin NAME
  std::vector<std::pair<int32_t, Term_id>> kids = {};  // (sink_bank role, child id), canonicalized

  bool operator==(const Term&) const = default;  // <== THE CONFIRMATION

  template <typename H>
  friend H AbslHashValue(H h, const Term& t) {  // <== the 64-bit FILTER, hhds facility
    uint64_t acc = hhds::hash_mu2(static_cast<uint64_t>(t.kind), static_cast<uint64_t>(t.op));
    acc = hhds::hash_mu2(acc, static_cast<uint64_t>(static_cast<uint32_t>(t.width)));
    acc = hhds::hash_mu2(acc, static_cast<uint64_t>(static_cast<uint32_t>(t.port)));
    acc = hhds::hash_mu2(acc, hash_util::fnv1a64(t.text));
    // Kids are already canonicalized (bank-bucketed, ids sorted within a bank,
    // banks in ascending role order), so a positional fold is exact here.
    for (const auto& [role, id] : t.kids) {
      acc = hhds::hash_mu2(acc, hhds::hash_mu2(static_cast<uint64_t>(static_cast<uint32_t>(role)), id));
    }
    return H::combine(std::move(h), acc);
  }
};

// One pool per folded_loop_identical call, SHARED by both Virtual_exprs: ids
// from different pools are incomparable, which would make every comparison
// false -- a false MISS, the safe direction, and the loop_roll_flat fixtures
// catch it immediately.
class Term_pool {
public:
  [[nodiscard]] Term_id intern(Term&& t) {
    if (auto it = intern_.find(t); it != intern_.end()) {
      return it->second;  // bucket hit CONFIRMED by Term::operator==
    }
    const auto id = static_cast<Term_id>(terms_.size());
    terms_.push_back(t);
    intern_.emplace(std::move(t), id);
    return id;
  }

private:
  absl::flat_hash_map<Term, Term_id> intern_;
  std::vector<Term> terms_;
};

int occurrence_width(const hhds::Occurrence_pin& pin) {
  if (pin.is_invalid()) {
    return 0;
  }
  if (gu::is_graph_input_pin(pin)) {
    auto io = pin.get_graph() == nullptr ? std::shared_ptr<hhds::GraphIO>{} : pin.get_graph()->get_io();
    if (io) {
      return gu::bits_of(pin, *io, pin.get_pin_name());
    }
  }
  return gu::bits_of(pin);
}

std::optional<hhds::Occurrence_pin> occurrence_value_input(const hhds::Occurrence_node& node, std::string_view name) {
  const auto pid = Ntype::get_sink_pid(gu::type_op_of(node), name);
  hhds::Occurrence_pin found;
  // Occurrence_node::inp_sorted_pins() is the hier-resolving pin walk: the
  // node-as-pin (port 0, where a banked cell's FIRST operand lives) first, then
  // ascending port order -- the raw inp_pins() would drop port 0 and lose the
  // order. Every edge of a sink pin shares that pin's port_id, so the pid filter
  // belongs on the SINK and skips exactly the edges the edge walk skipped. The
  // PLURAL get_driver_pins() is what makes "more than one driver" still
  // observable here (a compact loop's carry-in sink legitimately has two): the
  // singular reader would hand back drivers.front() and turn an ambiguous input
  // into a confident wrong answer.
  for (const auto& sink : node.inp_sorted_pins()) {
    if (sink.get_port_id() != pid) {
      continue;
    }
    for (const auto& driver : sink.get_driver_pins()) {
      if (!found.is_invalid()) {
        return std::nullopt;
      }
      found = driver;
    }
  }
  return found.is_invalid() ? std::nullopt : std::optional<hhds::Occurrence_pin>{found};
}

bool occurrence_all_bits_mask(const hhds::Occurrence_node& node) {
  if (gu::type_op_of(node) != Ntype_op::Get_mask) {
    return false;
  }
  const auto range = gu::bit_range(node);
  const auto value = occurrence_value_input(node, "a");
  return range && value && range->first == 0 && range->second == gu::bits_of(*value);
}

// at_width's per-graph CACHE identity (not the cross-design fold key): the
// pin's structural occurrence plus the requested width. It must never be a
// display name — two nodes in one body are allowed to share attrs::name (cgen
// de-collides them only at emit time), so a name-keyed cache hands the second
// cone the FIRST cone's fold key and two different functions fold alike.
struct Memo_key {
  hhds::Occurrence_index pin;
  int width = 0;

  bool operator==(const Memo_key&) const = default;

  template <typename H>
  friend H AbslHashValue(H h, const Memo_key& key) {
    return H::combine(std::move(h), key.pin, key.width);
  }
};

// Canonicalize a virtually-flattened combinational graph. The one intentional
// algebraic normalization is addition modulo the selected output width:
// intermediate full-width Get_mask fits may move across an all-positive Sum when both
// sides of the fit are at least that modulus. This is the exact bit-vector
// identity (a+b mod 2^W), and is what lets a compact carry chain compare with
// cprop's single n-ary reduction without materializing either representation.
class Virtual_expr {
public:
  // The pool is SHARED by the two sides being compared. Ids from different pools
  // are incomparable, so a split pool would make every comparison false -- a
  // false MISS, which is the safe direction and which the loop_roll_flat
  // fixtures catch immediately.
  Virtual_expr(hhds::Graph* graph, Term_pool& pool) : graph_(graph), view_(graph->occurrences()) { pool_ = &pool; }

  std::optional<std::vector<std::pair<std::string, Term_id>>> outputs() {
    if (graph_ == nullptr || graph_->get_io() == nullptr) {
      return std::nullopt;
    }
    std::vector<std::pair<std::string, Term_id>> result;
    auto out = view_.lift(graph_->get_output_node());
    // Occurrence_node (view_.lift): the hier-resolving SORTED pin walk, then the
    // PLURAL driver reader per sink -- one iteration per in-edge, in the same
    // order, which is all the edge walk ever was. The name/width lookup stays
    // INSIDE the driver loop on purpose: an output sink pin with no driver
    // contributed no edge, so it must not be width-checked now either.
    for (const auto& sink : out.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        const std::string name{sink.get_pin_name()};
        const int width = static_cast<int>(graph_->get_io()->get_bits(name));
        if (width <= 0) {
          return std::nullopt;
        }
        auto key = at_width(driver, width);
        if (!key) {
          return std::nullopt;
        }
        result.emplace_back(name, *key);
      }
    }
    std::sort(result.begin(), result.end(), [](const auto& lhs, const auto& rhs) { return lhs.first < rhs.first; });
    return result;
  }

  bool every_live_node_consumed() {
    for (const auto& node : view_.nodes(hhds::Node_order::forward)) {
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Sub) {
        continue;  // occurrence view also surfaces the expanded wrapper
      }
      if (is_state(op)) {
        return false;
      }
      if (node.has_out_edges() && !visited_.contains(node.get_occurrence_index())) {
        return false;
      }
    }
    return !failed_;
  }

private:
  std::optional<int64_t> loop_index_value(const hhds::Occurrence_pin& pin) const {
    if (!gu::is_graph_input_pin(pin) || pin.path().steps().empty() || graph_ == nullptr || graph_->get_io() == nullptr
        || graph_->get_io()->get_library() == nullptr) {
      return std::nullopt;
    }
    const auto& step = pin.path().steps().back();
    if (!step.ordinal) {
      return std::nullopt;
    }
    const auto sub = graph_->get_io()->get_library()->get_node(step.subnode);
    const auto loop = sub.subnode_loop();
    if (!loop || !loop->index_input || pin.get_port_id() != *loop->index_input) {
      return std::nullopt;
    }
    return loop->index_at(*step.ordinal);
  }

  std::optional<hhds::Occurrence_pin> loop_initial_driver(const hhds::Occurrence_pin& pin) const {
    if (!gu::is_graph_input_pin(pin) || pin.path().steps().size() != 1 || graph_ == nullptr || graph_->get_io() == nullptr
        || graph_->get_io()->get_library() == nullptr) {
      return std::nullopt;
    }
    const auto& step = pin.path().steps().back();
    if (!step.ordinal) {
      return std::nullopt;
    }
    const auto sub = graph_->get_io()->get_library()->get_node(step.subnode);
    if (sub.is_invalid() || !sub.is_loop_subnode()) {
      return std::nullopt;
    }
    for (const auto occurrence : sub.subnode_group().occurrences()) {
      if (occurrence.ordinal() != *step.ordinal) {
        continue;
      }
      for (const auto& binding : occurrence.input_bindings()) {
        if (binding.input_port() != pin.get_port_id() || binding.kind() != hhds::Input_binding_kind::carry_initial || binding.stored_edges().size() != 1) {
          continue;
        }
        return view_.lift(binding.stored_edges().front().driver);
      }
      break;
    }
    return std::nullopt;
  }

  std::optional<Term_id> at_width(const hhds::Occurrence_pin& pin, int width) {
    if (pin.is_invalid() || width <= 0) {
      failed_ = true;
      return std::nullopt;
    }
    const Memo_key memo_key{pin.get_occurrence_index(), width};
    if (auto it = memo_.find(memo_key); it != memo_.end()) {
      return it->second;
    }
    if (!active_.insert(memo_key).second) {
      failed_ = true;  // v1 is combinational; any residual cycle declines
      return std::nullopt;
    }

    std::optional<Term_id> result;
    if (pin.is_const()) {
      result = pool_->intern(Term{.kind = Term_kind::Const, .text = gu::const_of(pin).serialize()});
    } else if (gu::is_graph_input_pin(pin)) {
      if (auto index = loop_index_value(pin)) {
        result = pool_->intern(Term{.kind = Term_kind::Const, .text = Dlop::create_integer(*index)->serialize()});
      } else if (auto initial = loop_initial_driver(pin)) {
        result = at_width(*initial, width);
      } else {
        // The pin NAME is compared as bytes, not hashed into an identity.
        result = pool_->intern(Term{.kind = Term_kind::Input, .width = width, .port = gu::is_unsign(pin) ? 1 : 2, .text = std::string{pin.get_pin_name()}});
      }
    } else {
      const auto node = pin.get_master_node();
      visited_.insert(node.get_occurrence_index());
      const int native_width = occurrence_width(pin);

      // A zero-extension/truncation can be crossed only while it preserves the
      // modulus being compared. This deliberately does NOT make a narrowing
      // Get_mask globally transparent; outside an additive reduction it stays
      // a normal node with its own width and operand.
      if (occurrence_all_bits_mask(node)) {
        auto input = occurrence_value_input(node, "a");
        const bool input_preserves
            = input
              && ((input->is_const() && !gu::const_of(*input).has_unknowns() && !gu::const_of(*input).is_negative()) || occurrence_width(*input) >= width);
        if (input && native_width >= width && input_preserves) {
          result = at_width(*input, width);
        }
      }

      if (!result && gu::type_op_of(node) == Ntype_op::Sum && native_width >= width) {
        std::vector<Term_id> terms;
        if (collect_sum(pin, width, terms)) {
          // Sorting IDS is an exact canonical multiset representative. The old
          // sort was by HASH, so two colliding-but-different terms sorted
          // adjacently and folded alike; distinct terms now have distinct ids.
          std::sort(terms.begin(), terms.end());
          Term t{.kind = Term_kind::SumMod, .width = width};
          t.kids.reserve(terms.size());
          for (const auto& term : terms) {
            t.kids.emplace_back(0, term);
          }
          result = pool_->intern(std::move(t));
        }
      }

      if (!result) {
        auto key = native(pin);
        if (key) {
          result = occurrence_width(pin) == width ? *key : pool_->intern(Term{.kind = Term_kind::Fit, .width = width, .kids = {{0, *key}}});
        }
      }
    }

    active_.erase(memo_key);
    if (result) {
      memo_.emplace(memo_key, *result);
    }
    return result;
  }

  bool collect_sum(const hhds::Occurrence_pin& pin, int width, std::vector<Term_id>& terms) {
    if (pin.is_invalid()) {
      return false;
    }
    if (!pin.is_const() && !gu::is_graph_input_pin(pin)) {
      const auto node = pin.get_master_node();
      visited_.insert(node.get_occurrence_index());
      if (occurrence_all_bits_mask(node)) {
        auto input = occurrence_value_input(node, "a");
        const bool input_preserves
            = input
              && ((input->is_const() && !gu::const_of(*input).has_unknowns() && !gu::const_of(*input).is_negative()) || occurrence_width(*input) >= width);
        if (input && occurrence_width(pin) >= width && input_preserves) {
          return collect_sum(*input, width, terms);
        }
      }
      if (gu::type_op_of(node) == Ntype_op::Sum) {
        // A full-precision unsigned sum can also be distributed into a wider
        // comparison modulus. This matters when cprop drops a zero seed: the
        // first binary lane sum may be narrower than the final n-ary sum, but
        // neither representation has discarded a carry. Signed or unknown
        // operands keep their native fit so extension semantics remain exact.
        bool exact_unsigned_sum = gu::is_unsign(pin);
        // Occurrence_node: the hier-resolving SORTED pin walk (port 0 FIRST --
        // a Sum's first addend lives there, and raw inp_pins() would drop it),
        // then the PLURAL driver reader so a two-driver sink contributes BOTH
        // operands to the unsignedness question instead of only drivers.front().
        // `stop` is load-bearing: the edge walk's `break` left the WHOLE walk,
        // and an inner `break` would only leave one sink's drivers.
        bool stop = false;
        for (const auto& sink : node.inp_sorted_pins()) {
          for (const auto& driver : sink.get_driver_pins()) {
            // Added operands only. Bank parity, not the raw pid: every Sum
            // operand owns a pid, EVEN adds and ODD subtracts (graph/cell.hpp).
            if (Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) != 0) {
              exact_unsigned_sum = false;
              stop = true;
              break;
            }
            if (driver.is_const()) {
              const auto& value = gu::const_of(driver);
              if (value.has_unknowns() || value.is_negative()) {
                exact_unsigned_sum = false;
                stop = true;
                break;
              }
            } else if (!gu::is_unsign(driver)) {
              exact_unsigned_sum = false;
              stop = true;
              break;
            }
          }
          if (stop) {
            break;
          }
        }
        if (occurrence_width(pin) < width && !exact_unsigned_sum) {
          auto term = at_width(pin, width);
          if (!term) {
            return false;
          }
          terms.push_back(*term);
          return true;
        }
        bool any = false;
        // Occurrence_node: the hier-resolving SORTED pin walk plus the PLURAL
        // driver reader. `any` still ticks once per DRIVER, which is the
        // faithful per-edge count -- a two-driver sink contributes two operands
        // and both must reach collect_sum. `return` is unaffected by nesting,
        // and the bank test stays INSIDE the driver loop so an undriven sink
        // keeps contributing nothing, exactly as it did to the edge walk.
        for (const auto& sink : node.inp_sorted_pins()) {
          for (const auto& driver : sink.get_driver_pins()) {
            // The `as` BANK (even pid) is addition. Any subtract operand makes
            // this a non-associative shape and the fold declines.
            if (Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) != 0 || !collect_sum(driver, width, terms)) {
              return false;
            }
            any = true;
          }
        }
        return any;
      }
    }
    if (pin.is_const()) {
      const auto& c = gu::const_of(pin);
      if (!c.has_unknowns() && c.is_known_zero()) {
        // +0 is the additive identity of the modulus being compared: cprop
        // drops a Sum's lone zero addend, so the unrolled side may lack the
        // seed constant the compact virtual expansion still carries.
        return true;
      }
    }
    auto term = at_width(pin, width);
    if (!term) {
      return false;
    }
    terms.push_back(*term);
    return true;
  }

  std::optional<Term_id> native(const hhds::Occurrence_pin& pin) {
    if (pin.is_invalid() || pin.is_const() || gu::is_graph_input_pin(pin)) {
      return at_width(pin, std::max(1, occurrence_width(pin)));
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Sub || is_state(op) || op == Ntype_op::Invalid) {
      failed_ = true;
      return std::nullopt;
    }
    Term t{.kind = Term_kind::Node,
           .op = static_cast<uint32_t>(op),
           .width = std::max(0, occurrence_width(pin)),
           .port = static_cast<int32_t>(static_cast<uint32_t>(pin.get_port_id()))};

    absl::flat_hash_map<int, std::vector<Term_id>> by_port;
    // Occurrence_node: the hier-resolving SORTED pin walk -- node-as-pin (port
    // 0) first, then ascending port order, so a banked cell's first operand is
    // still folded in; the raw inp_pins() would silently drop it and fold two
    // different functions alike. The PLURAL driver reader matters just as much:
    // a compact loop's carry-in sink carries its seed AND the previous-ordinal
    // self edge, and pushing only drivers.front() would drop half a loop's carry
    // out of the signature -- a false "identical", which is the failure mode
    // semdiff exists not to have.
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        const int child_width = std::max(1, occurrence_width(driver));
        auto child = at_width(driver, child_width);
        if (!child) {
          return std::nullopt;
        }
        by_port[Ntype::sink_bank(op, sink.get_port_id())].push_back(*child);
      }
    }
    // Commutative WITHIN a sink BANK, never across banks -- structurally, not by
    // a mixer. Sort each bank's ids (commutativity inside the bank) and emit the
    // banks in ascending role order (ordering across banks). That is an EXACT
    // representation of the multiset of (bank, child) pairs the 128-bit
    // commutative combiner stood for, so acceptance is unchanged.
    std::vector<int> roles;
    roles.reserve(by_port.size());
    for (auto& [port, values] : by_port) {
      std::sort(values.begin(), values.end());
      roles.push_back(port);
    }
    std::sort(roles.begin(), roles.end());
    for (const auto role : roles) {
      for (const auto id : by_port[role]) {
        t.kids.emplace_back(static_cast<int32_t>(role), id);
      }
    }
    return pool_->intern(std::move(t));
  }

  hhds::Graph* graph_ = nullptr;
  hhds::Occurrences_view view_;
  absl::flat_hash_map<Memo_key, Term_id> memo_;
  Term_pool* pool_ = nullptr;
  absl::flat_hash_set<Memo_key> active_;
  absl::flat_hash_set<hhds::Occurrence_index> visited_;
  bool failed_ = false;
};

bool same_io_contract(hhds::Graph* a, hhds::Graph* b) {
  if (a == nullptr || b == nullptr || a->get_io() == nullptr || b->get_io() == nullptr) {
    return false;
  }
  auto describe = [](const auto& decls, char kind) {
    std::vector<std::string> out;
    for (const auto& decl : decls) {
      out.push_back(std::format("{}:{}:{}:{}", kind, decl.name, decl.bits, decl.unsign));
    }
    std::sort(out.begin(), out.end());
    return out;
  };
  return describe(a->get_io()->get_input_pin_decls(), 'i') == describe(b->get_io()->get_input_pin_decls(), 'i')
         && describe(a->get_io()->get_output_pin_decls(), 'o') == describe(b->get_io()->get_output_pin_decls(), 'o');
}

int graph_input_uses(const hhds::Pin_class& root, const hhds::Pin_class& wanted, absl::flat_hash_set<hhds::Class_index>& active) {
  if (root.is_invalid()) {
    return 0;
  }
  if (gu::is_graph_input_pin(root)) {
    return root.get_port_id() == wanted.get_port_id() ? 1 : 0;
  }
  if (root.is_const()) {
    return 0;
  }
  auto node = root.get_master_node();
  if (!active.insert(node.get_class_index()).second) {
    return -1;
  }
  int uses = 0;
  bool recursed = true;
  for_each_inp_operand(node, [&](const hhds::Pin_class&, const hhds::Pin_class& driver) {
    const int n = graph_input_uses(driver, wanted, active);
    if (n < 0) {
      recursed = false;
      return false;
    }
    uses += n;
    return true;
  });
  if (!recursed) {
    return -1;
  }
  active.erase(node.get_class_index());
  return uses;
}

}  // namespace

bool folded_loop_identical(hhds::Graph* compact, hhds::Graph* unrolled, bool stamp_matches) {
  if (!same_io_contract(compact, unrolled)) {
    return false;
  }

  hhds::Node_class loop;
  for (const auto& node : compact->body().nodes(hhds::Node_order::forward)) {
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      if (!node.is_loop_subnode() || !loop.is_invalid()) {
        return false;
      }
      loop = node;
    } else if (is_state(gu::type_op_of(node))) {
      return false;
    }
  }
  if (loop.is_invalid()) {
    return false;
  }
  for (const auto& node : unrolled->body().nodes(hhds::Node_order::forward)) {
    if (gu::type_op_of(node) == Ntype_op::Sub || is_state(gu::type_op_of(node))) {
      return false;
    }
  }

  const auto descriptor = loop.subnode_loop();
  const auto body = loop.get_subnode_graph();
  if (!descriptor || !body || descriptor->count < 2 || descriptor->count > (1u << 20) || !descriptor->index_input || descriptor->activation_input
      || descriptor->next_active_output) {
    return false;
  }
  const auto carries = loop.subnode_group().carries();
  if (carries.size() != 1) {
    return false;
  }
  for (const auto& node : body->body().nodes(hhds::Node_order::forward)) {
    if (gu::type_op_of(node) == Ntype_op::Sub || is_state(gu::type_op_of(node))) {
      return false;  // nested/stateful lanes decline in v1
    }
  }

  auto input_decl = [&](hhds::Port_id pid) -> const hhds::GraphIO::DeclaredIoPin* {
    for (const auto& decl : body->get_io()->get_input_pin_decls()) {
      if (decl.port_id == pid) {
        return &decl;
      }
    }
    return nullptr;
  };
  auto output_decl = [&](hhds::Port_id pid) -> const hhds::GraphIO::DeclaredIoPin* {
    for (const auto& decl : body->get_io()->get_output_pin_decls()) {
      if (decl.port_id == pid) {
        return &decl;
      }
    }
    return nullptr;
  };
  const auto* index_decl = input_decl(*descriptor->index_input);
  const auto* carry_idecl = input_decl(carries.front().input_port());
  const auto* carry_odecl = output_decl(carries.front().output_port());
  if (index_decl == nullptr || carry_idecl == nullptr || carry_odecl == nullptr || carry_idecl->bits == 0 || carry_idecl->bits != carry_odecl->bits
      || !carry_idecl->unsign || !carry_odecl->unsign) {
    return false;
  }
  const auto index_pin = body->get_input_pin(index_decl->name);
  const auto carry_pin = body->get_input_pin(carry_idecl->name);
  if (index_pin.is_invalid() || carry_pin.is_invalid()) {
    return false;
  }

  // One body output, driven by an additive node with exactly one carry operand
  // and one lane operand. The lane must abstract exactly one index use and no
  // carry use; the carry operand must contain exactly one carry and no index.
  hhds::Pin_class carry_driver;
  size_t output_edges = 0;
  // The loop BODY's output node: one port, one sink pin, one driver -- never a
  // compact-loop Sub, so the pin walk counts exactly what the edge walk did.
  for (const auto& sink : body->get_output_node().inp_sorted_pins()) {
    ++output_edges;
    if (sink.get_pin_name() == carry_odecl->name) {
      carry_driver = sink.get_driver_pin();
    }
  }
  if (output_edges != 1 || carry_driver.is_invalid() || carry_driver.is_const() || gu::is_graph_input_pin(carry_driver)
      || gu::type_op_of(carry_driver.get_master_node()) != Ntype_op::Sum) {
    return false;
  }
  int carry_operands = 0;
  int lane_operands = 0;
  // `carry_driver`'s master is a Sum (checked just above), never a compact-loop
  // Sub: every operand owns a sink pid, so the pin walk IS the operand walk.
  for (const auto& sink : carry_driver.get_master_node().inp_sorted_pins()) {
    if (Ntype::sink_bank(Ntype_op::Sum, sink.get_port_id()) != 0) {
      return false;  // a subtracted operand: not the carry shape this matches
    }
    const auto operand = sink.get_driver_pin();
    absl::flat_hash_set<hhds::Class_index> active_index;
    absl::flat_hash_set<hhds::Class_index> active_carry;
    const int index_uses = graph_input_uses(operand, index_pin, active_index);
    const int carry_uses = graph_input_uses(operand, carry_pin, active_carry);
    if (index_uses < 0 || carry_uses < 0) {
      return false;
    }
    if (index_uses == 0 && carry_uses == 1) {
      ++carry_operands;
    } else if (index_uses == 1 && carry_uses == 0) {
      ++lane_operands;
    } else {
      return false;
    }
  }
  if (carry_operands != 1 || lane_operands != 1) {
    return false;
  }

  Term_pool term_pool;  // ONE pool: see the Virtual_expr ctor
  Virtual_expr compact_expr(compact, term_pool);
  Virtual_expr unrolled_expr(unrolled, term_pool);
  const auto compact_outputs = compact_expr.outputs();
  const auto unrolled_outputs = unrolled_expr.outputs();
  const bool compact_live = compact_outputs && compact_expr.every_live_node_consumed();
  const bool unrolled_live = unrolled_outputs && unrolled_expr.every_live_node_consumed();
  if (!compact_outputs || !unrolled_outputs || *compact_outputs != *unrolled_outputs || !compact_live || !unrolled_live) {
    return false;
  }

  // The only mutation is an inspectable correspondence attribute after every
  // hard gate has discharged. No nodes or edges are added/removed.
  if (stamp_matches) {
    gu::set_match(loop, 1);
    for (const auto& node : body->body().nodes(hhds::Node_order::forward)) {
      gu::set_match(node, 1);
    }
    for (const auto& node : unrolled->body().nodes(hhds::Node_order::forward)) {
      gu::set_match(node, 1);
    }
  }
  return true;
}

bool structural_equivalent_traversal(hhds::Graph* a, hhds::Graph* b, const Semdiff_options& opts, const Node_pair_check& node_check) {
  if (a == nullptr || b == nullptr) {
    return false;
  }
  auto fail = [&](std::string_view reason) {
    if (opts.verbose) {
      std::print("semdiff exact traversal: {}\n", reason);
    }
    return false;
  };

  // ---- Analyze both sides once: fsig pairs the acyclic majority robustly, so
  // the traversal only has to resolve the cycle cores. build_sides seeds cut
  // points (state + blackbox Subs) exactly as the signature path, so the two
  // agree on what a source is.
  Side sa, sb;
  Match_result scratch;
  build_sides(a, b, opts, sa, sb, scratch);
  // A proven rewiring between compare points is a real difference -- never a
  // stalled-signature false miss -- so do not try to rescue it.
  if (scratch.cut_violated != 0) {
    return fail("compare-point cut violated");
  }

  Bimap ab, ba;  // a<->b node bijection
  auto try_pair = [&](const hhds::Node_class& na, const hhds::Node_class& nb) -> bool {
    auto ci_a = na.get_class_index();
    auto ci_b = nb.get_class_index();
    auto ia = ab.find(ci_a);
    auto ib = ba.find(ci_b);
    if (ia != ab.end() || ib != ba.end()) {
      return ia != ab.end() && ia->second == ci_b && ib != ba.end() && ib->second == ci_a;  // consistent?
    }
    ab.emplace(ci_a, ci_b);
    ba.emplace(ci_b, ci_a);
    return true;
  };

  // ---- Pair the acyclic majority by forward signature (1:1 in fcommon). This
  // is only DISCOVERY -- a signature collision would mispair, but verify rejects
  // any inconsistent edge, so it can only cost a false miss, never a false hit.
  {
    absl::flat_hash_map<uint64_t, hhds::Node_class> fa, fb;
    absl::flat_hash_set<uint64_t> fa_dup, fb_dup;
    auto bucket = [](Side& s, absl::flat_hash_map<uint64_t, hhds::Node_class>& m, absl::flat_hash_set<uint64_t>& dup) {
      for (const auto& node : s.order) {
        auto it = s.fsig.find(node.get_class_index());
        if (it == s.fsig.end()) {
          continue;
        }
        if (!m.try_emplace(it->second, node).second) {
          dup.insert(it->second);
        }
      }
    };
    bucket(sa, fa, fa_dup);
    bucket(sb, fb, fb_dup);
    for (const auto& [v, na] : fa) {
      if (fa_dup.contains(v)) {
        continue;
      }
      auto it = fb.find(v);
      if (it == fb.end() || fb_dup.contains(v)) {
        continue;
      }
      try_pair(na, it->second);
    }
  }

  // Artifact validation compares a graph with a persistence/copy descendant.
  // HHDS preserves debug nids across that operation, so they provide an exact
  // discovery candidate for symmetric nodes that signatures cannot pair 1:1
  // (notably duplicate-name state cuts, which traversal intentionally does not
  // cross). This is enabled only by exact_fallback. The ids are not proof: the
  // complete node-kind/interface/input-edge bijection below still verifies
  // every candidate and rejects any rewiring or semantic change.
  if (opts.exact_fallback) {
    absl::flat_hash_map<uint64_t, hhds::Node_class> by_debug_nid;
    for (const auto& node : sb.order) {
      by_debug_nid.try_emplace(node.get_debug_nid(), node);
    }
    for (const auto& node : sa.order) {
      if (ab.contains(node.get_class_index())) {
        continue;
      }
      auto it = by_debug_nid.find(node.get_debug_nid());
      if (it != by_debug_nid.end() && node_kind_key(node) == node_kind_key(it->second)) {
        try_pair(node, it->second);
      }
    }
  }

  // ---- Forward traversal to reach the cycle cores the signature stranded.
  // Worklist of matched driver pins (a signal correspondence); a visited set on
  // the a-side pin keeps each processed once. mismatch=true aborts the rescue.
  std::vector<std::pair<hhds::Pin_class, hhds::Pin_class>> work;
  absl::flat_hash_set<std::pair<uint64_t, uint32_t>> seen_pin;
  bool mismatch = false;

  auto enqueue = [&](const hhds::Pin_class& pa, const hhds::Pin_class& pb) {
    auto key = std::make_pair(static_cast<uint64_t>(pa.get_master_node().get_class_index().value), static_cast<uint32_t>(pa.get_port_id()));
    if (seen_pin.insert(key).second) {
      work.emplace_back(pa, pb);
    }
  };

  // The distinct output driver pins of a node, keyed for cross-side matching
  // (Sub: by name; else by port_id). out_sorted_pins() yields exactly that -- each
  // connected DRIVER pin once -- where out_edges() repeated one per sink and the
  // bseen/aseen sets existed only to undo the repetition. They stay because the
  // Sub key is a NAME, and two pins are still allowed to share one; for the
  // port_id key they are now provably redundant (distinct pins, distinct pids).
  auto enqueue_node_outputs = [&](const hhds::Node_class& na, const hhds::Node_class& nb) {
    bool sub = gu::type_op_of(na) == Ntype_op::Sub;
    absl::flat_hash_map<uint64_t, hhds::Pin_class> bmap;
    absl::flat_hash_set<uint64_t> bseen;
    for (const auto& drv : nb.out_sorted_pins()) {
      uint64_t k = sub ? hstr(drv.get_pin_name()) : static_cast<uint64_t>(static_cast<uint32_t>(drv.get_port_id()));
      if (bseen.insert(k).second) {
        bmap.emplace(k, drv);
      }
    }
    absl::flat_hash_set<uint64_t> aseen;
    for (const auto& drv : na.out_sorted_pins()) {
      uint64_t k = sub ? hstr(drv.get_pin_name()) : static_cast<uint64_t>(static_cast<uint32_t>(drv.get_port_id()));
      if (!aseen.insert(k).second) {
        continue;
      }
      auto it = bmap.find(k);
      if (it != bmap.end()) {
        enqueue(drv, it->second);
      }
    }
  };

  // Seed 1: graph inputs by name normally, or by port id for a deliberately
  // renamable enclosing region boundary.
  {
    absl::flat_hash_map<std::string, hhds::Pin_class> bin;
    auto input_key = [&](const hhds::Pin_class& pin) {
      return opts.matching_io_names ? std::string{pin.get_pin_name()} : std::to_string(static_cast<uint32_t>(pin.get_port_id()));
    };
    // Driver pins of the INPUT node -- one per graph input port. Same reason as
    // enqueue_node_outputs: only `e.driver` was ever read, and out_edges()
    // repeated it once per consumer (a clock input, once per flop in the body).
    for (const auto& drv : b->get_input_node().out_sorted_pins()) {
      bin.try_emplace(input_key(drv), drv);
    }
    absl::flat_hash_set<std::string> adone;
    for (const auto& drv : a->get_input_node().out_sorted_pins()) {
      auto key = input_key(drv);
      if (!adone.insert(key).second) {
        continue;
      }
      auto it = bin.find(key);
      if (it != bin.end()) {
        enqueue(drv, it->second);
      }
    }
  }
  // Seed 2: outputs of every already-paired node (fsig pairs + cut points).
  for (const auto& [ci_a, ci_b] : ab) {
    enqueue_node_outputs(a->get_node(ci_a), b->get_node(ci_b));
  }

  // A cycle node's canonical bucket key: op + width + its resolved inputs (an
  // unresolved fanin folds a "?" placeholder), which tells mux(sel,a,self) from
  // mux(sel,b,self) even before the self edge is closed.
  auto canon = [&](const hhds::Node_class& node, bool a_side) -> uint64_t {
    uint64_t h = node_kind_key(node);
    absl::flat_hash_map<int, std::vector<uint64_t>> by_port;
    for_each_inp_operand(node, [&](const hhds::Pin_class& sink, const hhds::Pin_class& driver) {
      bool resolved;
      uint64_t d = driver_desc(driver, a_side, ab, ba, resolved);
      by_port[Ntype::sink_bank(gu::type_op_of(node), sink.get_port_id())].push_back(resolved ? d : hstr("\x01?"));
      return true;
    });
    return fold_operands(h, by_port);
  };

  // Seed 3: an unpaired node whose operands are all constants or graph inputs -- a tied-off instance,
  // one of several identical hot muxes. Neither a signature (identical siblings collide) nor a paired
  // driver (constants are not worklist drivers) ever reaches it. Pair such nodes by operand description
  // and debug nid; state cells keep their own name-based pairing. The exact verify below stays the
  // only soundness gate.
  {
    auto source_only_nodes = [&](hhds::Graph* g, bool a_side) {
      std::vector<hhds::Node_class> out;
      for (auto node : g->body().nodes(hhds::Node_order::forward)) {
        if (is_state(gu::type_op_of(node)) || (a_side ? ab.contains(node.get_class_index()) : ba.contains(node.get_class_index()))) {
          continue;
        }
        bool source_only = true;
        for_each_inp_operand(node, [&](const hhds::Pin_class&, const hhds::Pin_class& driver) {
          source_only = source_only && (driver.is_const() || gu::is_graph_input_pin(driver));
          return source_only;
        });
        if (source_only) {
          out.push_back(node);
        }
      }
      std::sort(out.begin(), out.end(), [&](const hhds::Node_class& x, const hhds::Node_class& y) {
        const auto xc = canon(x, a_side);
        const auto yc = canon(y, a_side);
        return xc != yc ? xc < yc : x.get_debug_nid() < y.get_debug_nid();
      });
      return out;
    };
    auto nodes_a = source_only_nodes(a, true);
    auto nodes_b = source_only_nodes(b, false);
    size_t i = 0, j = 0;
    while (i < nodes_a.size() && j < nodes_b.size() && !mismatch) {
      const auto ka = canon(nodes_a[i], true);
      const auto kb = canon(nodes_b[j], false);
      if (ka < kb) {
        ++i;
      } else if (ka > kb) {
        ++j;
      } else {
        if (!try_pair(nodes_a[i], nodes_b[j])) {
          mismatch = true;
          break;
        }
        enqueue_node_outputs(nodes_a[i], nodes_b[j]);
        ++i;
        ++j;
      }
    }
  }

  while (!work.empty() && !mismatch) {
    auto [da, db] = work.back();
    work.pop_back();
    // Unpaired, non-cut, non-output consumers on each side.
    auto gather = [&](const hhds::Pin_class& d, bool a_side, std::vector<hhds::Node_class>& out) {
      absl::flat_hash_set<hhds::Class_index> dedup;
      for (const auto& e : d.out_edges()) {
        if (gu::is_graph_output_pin(e.sink)) {
          continue;
        }
        auto sn = e.sink.get_master_node();
        // A state cell is an anchor: paired by fsig-seed, its inputs are obligations. An UNPAIRED Sub
        // is not: when a combinational loop runs through a child instance, its operands never got a
        // forward signature, so nothing seeded it. Pair it here, from a driver both sides already
        // agree on; verify below still checks its interface and every input edge.
        if (is_cut(sn, opts.blackbox_subs) && gu::type_op_of(sn) != Ntype_op::Sub) {
          continue;
        }
        auto ci = sn.get_class_index();
        if ((a_side ? ab.contains(ci) : ba.contains(ci))) {
          continue;  // already paired
        }
        if (dedup.insert(ci).second) {
          out.push_back(sn);
        }
      }
    };
    std::vector<hhds::Node_class> alist, blist;
    gather(da, true, alist);
    gather(db, false, blist);
    if (alist.empty() && blist.empty()) {
      continue;
    }
    auto by_canon = [&](std::vector<hhds::Node_class>& v, bool a_side) {
      std::sort(v.begin(), v.end(), [&](const hhds::Node_class& x, const hhds::Node_class& y) {
        const auto xcanon = canon(x, a_side);
        const auto ycanon = canon(y, a_side);
        if (xcanon != ycanon) {
          return xcanon < ycanon;
        }
        // Persistence/copy preserves debug nids, while HHDS is free to change
        // flat-storage traversal order. Without this tie-break, equal-canonical
        // symmetric consumers are zipped in side-local storage order and the
        // exact verification below rejects an otherwise identical copied graph.
        // A non-preserving build may still choose a different pairing, but the
        // final node/edge bijection remains the sole acceptance gate.
        return x.get_debug_nid() < y.get_debug_nid();
      });
    };
    by_canon(alist, true);
    by_canon(blist, false);
    // Zip same-canon consumers; a canon present on only one side is left for
    // another driver / caught by verify -- discovery must not abort here.
    size_t i = 0, j = 0;
    while (i < alist.size() && j < blist.size()) {
      uint64_t ka = canon(alist[i], true);
      uint64_t kb = canon(blist[j], false);
      if (ka < kb) {
        ++i;
      } else if (ka > kb) {
        ++j;
      } else {
        if (!try_pair(alist[i], blist[j])) {
          mismatch = true;
          break;
        }
        enqueue_node_outputs(alist[i], blist[j]);
        ++i;
        ++j;
      }
    }
  }
  if (mismatch) {
    return fail("discovery produced an inconsistent pairing");
  }

  // ---- VERIFY: the exact, sole soundness gate. Every user node on both sides
  // must be paired (a total bijection), and every paired node must agree on op,
  // width, Sub interface, and -- the crux -- its full input-edge multiset under
  // the bijection. A wrong discovery pairing, a rewiring, or an unreached node
  // all surface here as an inequality, so a `true` is a genuine isomorphism.
  for (auto node : a->body().nodes(hhds::Node_order::forward)) {
    if (!ab.contains(node.get_class_index())) {
      std::string why;
      if (opts.verbose) {
        for_each_inp_operand(node, [&](const hhds::Pin_class& sink, const hhds::Pin_class& driver) {
          (void)sink;
          if (gu::is_graph_input_pin(driver)) {
            why += " [in]";
          } else if (driver.is_const()) {
            why += " [const]";
          } else {
            auto dm = driver.get_master_node();
            why += std::format(" [{}#{}{}]", Ntype::get_name(gu::type_op_of(dm)), dm.get_debug_nid(),
                               ab.contains(dm.get_class_index()) ? " paired" : " UNPAIRED");
          }
          return true;
        });
      }
      return fail(std::format("unpaired ref node {} ({}) drivers:{}", node.get_debug_nid(), Ntype::get_name(gu::type_op_of(node)), why));
    }
  }
  size_t b_nodes = 0;
  for (auto node : b->body().nodes(hhds::Node_order::forward)) {
    if (!ba.contains(node.get_class_index())) {
      return fail(std::format("unpaired impl node {} ({})", node.get_debug_nid(), Ntype::get_name(gu::type_op_of(node))));
    }
    ++b_nodes;
  }
  if (ab.size() != b_nodes) {
    return fail("pairing is not a total bijection");
  }
  for (auto na : a->body().nodes(hhds::Node_order::forward)) {
    auto nb = b->get_node(ab.at(na.get_class_index()));
    if (node_check && !node_check(na, nb)) {
      return fail(std::format("node annotation mismatch at ref node {}", na.get_debug_nid()));
    }
    if (gu::type_op_of(na) != gu::type_op_of(nb)) {
      return fail(std::format("op mismatch at ref node {}", na.get_debug_nid()));
    }
    if (gu::type_op_of(na) == Ntype_op::Sub) {
      if (sub_iface_key(na) != sub_iface_key(nb)) {
        return fail(std::format("Sub interface mismatch at ref node {}", na.get_debug_nid()));
      }
    } else if (node_out_bits(na) != node_out_bits(nb)) {
      return fail(std::format("width mismatch at ref node {}", na.get_debug_nid()));
    }
    bool oka, okb;
    auto da = input_descs(na, true, ab, ba, opts.edge_signs, oka);
    auto db = input_descs(nb, false, ab, ba, opts.edge_signs, okb);
    if (!oka || !okb || da != db) {
      return fail(std::format("input-edge mismatch at ref node {}", na.get_debug_nid()));
    }
  }
  if (node_check && (!node_check(a->get_input_node(), b->get_input_node()) || !node_check(a->get_output_node(), b->get_output_node()))) {
    return fail("graph IO annotation mismatch");
  }
  // Graph outputs are compare points too (not forward_class nodes): the output
  // node's input-edge multiset must correspond, or a swapped/rewired output slips
  // through the node bijection.
  {
    bool oka, okb;
    auto da = input_descs(a->get_output_node(), true, ab, ba, opts.edge_signs, oka);
    auto db = input_descs(b->get_output_node(), false, ab, ba, opts.edge_signs, okb);
    if (!oka || !okb || da != db) {
      return fail("graph-output edge mismatch");
    }
  }
  return true;
}

namespace {

// One def's digest, recursing into resolvable Sub bodies (Merkle). `memo` and
// `visiting` are shared across the whole canonical_digest() call so shared
// children in the instance DAG are digested once and a cycle is caught.
Canonical_digest digest_one(hhds::Graph* g, const Digest_resolver& resolve, absl::flat_hash_map<hhds::Gid, Canonical_digest>& memo,
                            absl::flat_hash_set<hhds::Gid>& visiting, Sub_fold sub_fold, bool matching_io_names, bool snapshot = false) {
  Canonical_digest d;
  if (g == nullptr) {
    return d;
  }

  Semdiff_options opts;
  opts.matching_names = true;  // state cells keyed by hierarchical name — lec's
  opts.matching_io_names = matching_io_names;
  opts.edge_signs = sub_fold == Sub_fold::merkle;
  // correspondence basis, so digest-equal transfers
  //
  // A NAMED Sub instance is a cut point, seeded by its instance
  // name like a state cell. A mapped netlist keeps its state inside Subs (a
  // Liberty flop, a mapped region holding registers), so a Q -> logic -> D loop
  // through one is a combinational cycle to the forward pass. That stalled the
  // whole loop cone -- and with it every native state cell it feeds (a kept
  // memory) -- so every mapped netlist was undigestable and its STA was never
  // reused. The instance's operands are folded as an obligation below and its
  // body digest is still folded by the Merkle step, so the digest loses
  // nothing. An ANONYMOUS instance (pass.partition's region instances are) is
  // keyed by its def name when that def is instantiated exactly once here --
  // the def name is then a unique, content-stable instance identity. Several
  // anonymous instances of one def stay structural (no stable tiebreak).
  // A NAMED compact loop (`u_loop_<n>`) is a cut point the same way: its carry
  // output feeds its own carry input, a self-edge the forward pass reads as a
  // combinational cycle, so every cone behind a carried loop stalled and the
  // def -- and through the Merkle fold every ancestor -- was undigestable: a
  // rolled design never reused one LEC verdict (gemmini's Mesh, MeshWithDelays
  // and top re-proved on every warm run). Nothing is lost: node_kind_key folds
  // the loop descriptor (count, index, carries), the operands are folded as
  // the instance's obligation and the body digest by the Merkle step.
  absl::flat_hash_map<hhds::Class_index, uint64_t> seeds;
  absl::flat_hash_set<hhds::Class_index> named_cuts;
  absl::flat_hash_map<hhds::Gid, int> anonymous_uses;
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    if (gu::type_op_of(node) == Ntype_op::Sub && node.get_name().empty() && !node.is_loop_subnode()) {
      ++anonymous_uses[node.get_subnode_gid()];
    }
  }
  for (auto node : g->body().nodes(hhds::Node_order::forward)) {
    const auto op = gu::type_op_of(node);
    if (is_persistent_state(node)) {
      const auto key = state_key(g, node);
      if (!snapshot && key.starts_with("f:")) {
        return {};  // anonymous state has only a snapshot-local debug nid
      }
      seeds.emplace(node.get_class_index(), hcombine(hstr("\x01state"), hstr(key)));
    } else if (op == Ntype_op::Sub) {
      uint64_t seed = 0;
      if (!node.get_name().empty()) {
        seed = hcombine(hcombine(hstr("\x01inst"), hstr(node.get_name())), node_kind_key(node));
      } else if (auto io = node.get_subnode_io(); io && anonymous_uses[node.get_subnode_gid()] == 1) {
        seed = hcombine(hcombine(hstr("\x01inst1"), hstr(io->get_name())), node_kind_key(node));
      }
      if (seed != 0) {
        seeds.emplace(node.get_class_index(), seed);
        named_cuts.insert(node.get_class_index());
      }
    }
  }
  Side s = analyze(g, opts, &seeds, /*collect_matches=*/false);
  // A persisted copy has the same node indices as the source graph. Where a
  // feedback cone has no canonical forward identity, use that local index and
  // fold *all* incoming edges below. This identity is private to the compile
  // snapshot. Proof caches still require allocation-independent signatures.
  if (snapshot) {
    const auto seeded = seeds.size();
    for (const auto& node : s.order) {
      const auto ci = node.get_class_index();
      if (!s.fsig.contains(ci)) {
        seeds.emplace(ci, hcombine(hstr("\x01snapshot"), static_cast<uint64_t>(node.get_debug_nid())));
        named_cuts.insert(ci);
      }
    }
    if (seeds.size() != seeded) {
      s = analyze(g, opts, &seeds, /*collect_matches=*/false);
    }
  }

  // Order-independent fold: one token per node (fsig = input-cone identity,
  // bsig = output-cone identity, kind = local shape), sorted so allocation /
  // iteration order can never leak into the digest. The canonical form follows
  // pass/submatch's convention: sort the constituent hashes, then mix.
  std::vector<uint64_t> toks;
  toks.reserve(s.order.size() + 16);
  absl::flat_hash_map<hhds::Gid, uint64_t> bodyless;  // declared ports of an instantiated def without a body
  for (const auto& node : s.order) {
    auto ci = node.get_class_index();
    uint64_t f = 0;
    uint64_t b = 0;
    if (auto it = s.fsig.find(ci); it != s.fsig.end()) {
      f = it->second;
    }
    if (auto it = s.bsig.find(ci); it != s.bsig.end()) {
      b = it->second;
    }
    uint64_t tok = hcombine(hcombine(f, b), node_kind_key(node));
    // A state cell's fsig is its NAME: the forward pass never folds its
    // operands, and a constant operand (a reset value on `initial`, a constant
    // din) is not a node, so nothing above sees it. Fold the cell's
    // compare-point obligation (its operands, exactly as structural_match
    // checks them), or two designs that differ only in a register's reset
    // value share one digest -- and the lec verdict cache replayed a PROVEN
    // onto the refuted one. An operand without a forward signature leaves the
    // def undigestable (never cached) rather than silently under-keyed.
    if (is_persistent_state(node)) {
      uint64_t cs = 0;
      if (!cut_signature(s, node, cs)) {
        return {};
      }
      tok = hcombine(hcombine(tok, hstr("\x01cut")), cs);
    } else if (named_cuts.contains(ci)) {
      // A seeded instance's fsig is its name; its operands live here. One that
      // is still unsigned (a comb loop through anonymous instances) hides how the
      // whole loop cone is wired, so a proof digest refuses it like an unsigned
      // state operand. The interface fold keeps the instance without them.
      if (uint64_t cs = 0; cut_signature(s, node, cs)) {
        tok = hcombine(hcombine(tok, hstr("\x01instcut")), cs);
      } else if (snapshot || node.is_loop_subnode() || sub_fold == Sub_fold::merkle) {
        return {};
      }
    } else if (f == 0 && sub_fold == Sub_fold::merkle && gu::type_op_of(node) == Ntype_op::Sub) {
      return {};  // one of several anonymous instances of a def, in or behind such a loop: the same refusal
    }
    // interface mode: a Sub folds ONLY its def identity (the gid in node_kind_key)
    // and its boundary connectivity (already in f/b) -- exactly a bodyless
    // blackbox. abc region reuse needs this: a child-body edit must not invalidate
    // the parent region's already-mapped netlist.
    if (sub_fold == Sub_fold::merkle) {
      if (auto gid = node.get_subnode_gid(); gid != hhds::Gid_invalid) {
        // Hierarchical (Merkle) fold: a Sub with a resolvable body takes the
        // CHILD'S digest as its identity — an edited child that the encoder
        // flattens into this def's proof must change this digest, or a cached
        // verdict would go stale. No body => true blackbox (UF in proofs): the
        // def-name identity already folded by node_kind_key stands.
        if (hhds::Graph* child = resolve ? resolve(gid) : nullptr) {
          Canonical_digest cd;
          if (auto it = memo.find(gid); it != memo.end()) {
            cd = it->second;
          } else {
            if (!visiting.insert(gid).second) {
              return {};  // instantiation cycle: not digestable
            }
            cd = digest_one(child, resolve, memo, visiting, sub_fold, true);
            visiting.erase(gid);
            memo.emplace(gid, cd);
          }
          if (!cd.valid) {
            return {};  // an undigestable child poisons every ancestor
          }
          tok = hcombine(hcombine(tok, cd.h0), cd.h1);
        } else if (auto io = node.get_subnode_io(); io) {
          // No body to fold: the declared ports are all a proof knows about the instance. The port ids tie the names
          // to the edges, as for a body.
          auto [it, fresh] = bodyless.try_emplace(gid, 0);
          if (fresh) {
            it->second = sub_iface_key(node);
            for (const auto& p : io->get_input_pin_decls()) {
              it->second = hcombine(it->second, hcombine(hstr(p.name), static_cast<uint64_t>(p.port_id)));
            }
            for (const auto& p : io->get_output_pin_decls()) {
              it->second = hcombine(it->second, hcombine(hstr(p.name), static_cast<uint64_t>(p.port_id)));
            }
          }
          tok = hcombine(tok, it->second);
        }
      }
    }
    toks.push_back(tok);
  }
  // The module interface, explicitly: lec pairs IO by name, a dangling port
  // never shows up in any node signature above, and the name<->port_id binding
  // is part of the identity (a parent's edges carry port ids; permuting the
  // binding changes what those edges mean without touching this graph's nodes).
  // Width is read the way the lec encoder reads it (pin bits attr with decl
  // fallback — graph_util::real_width), so digest-equal implies encode-equal.
  auto gio = g->get_io();
  for (const auto& dio : gio->get_input_pin_decls()) {
    uint64_t t = hcombine(hstr("\x01idecl"), matching_io_names ? hstr(dio.name) : static_cast<uint64_t>(dio.port_id));
    t = hcombine(t, static_cast<uint64_t>(static_cast<uint32_t>(gu::bits_of(g->get_input_pin(dio.name), *gio, dio.name))));
    t = hcombine(t, static_cast<uint64_t>(dio.port_id) | (static_cast<uint64_t>(dio.unsign) << 32U));
    // A declared range limits the inputs a proof covers: part of its claim.
    if (auto ipin = g->get_input_pin(dio.name); !ipin.is_invalid() && ipin.attr(livehd::attrs::declared_port_range).has()) {
      const auto range = ipin.attr(livehd::attrs::declared_port_range).get();
      t = hcombine(hcombine(hcombine(t, hstr("\x01range")), static_cast<uint64_t>(range.min)), static_cast<uint64_t>(range.max));
    }
    toks.push_back(t);
  }
  for (const auto& dio : gio->get_output_pin_decls()) {
    uint64_t t = hcombine(hstr("\x01odecl"), matching_io_names ? hstr(dio.name) : static_cast<uint64_t>(dio.port_id));
    t = hcombine(t, static_cast<uint64_t>(static_cast<uint32_t>(gu::bits_of(g->get_output_pin(dio.name), *gio, dio.name))));
    t = hcombine(t, static_cast<uint64_t>(dio.port_id) | (static_cast<uint64_t>(dio.unsign) << 32U));
    // What drives the output: a constant (`q = 5`) is no node, so the node
    // tokens above cannot tell `q = 5` from `q = 6`.
    if (auto opin = g->get_output_pin(dio.name); !opin.is_invalid()) {
      for (const auto& drv : opin.get_driver_pins()) {
        uint64_t ds = 0;
        if (!resolve_driver(s, drv, ds)) {
          return {};
        }
        t = hcombine(t, ds);
      }
    }
    toks.push_back(t);
  }
  std::sort(toks.begin(), toks.end());

  uint64_t h0 = 0x1ec0ffee2f0c0deULL;
  uint64_t h1 = 0x5a17ed15c0ffee5ULL;
  for (uint64_t t : toks) {
    h0 = hcombine(h0, t);
    h1 = hcombine(h1, mix64(t ^ 0x9e3779b97f4a7c15ULL));
  }
  d.h0 = h0;
  d.h1 = h1;
  d.valid = true;
  return d;
}

}  // namespace

Canonical_digest canonical_digest(hhds::Graph* g, const Digest_resolver& resolve, Sub_fold sub_fold, bool matching_io_names) {
  absl::flat_hash_map<hhds::Gid, Canonical_digest> memo;
  return canonical_digest(g, resolve, memo, sub_fold, matching_io_names);
}

Canonical_digest canonical_digest(hhds::Graph* g, const Digest_resolver& resolve, absl::flat_hash_map<hhds::Gid, Canonical_digest>& memo, Sub_fold sub_fold,
                                  bool matching_io_names) {
  if (g == nullptr) {
    return {};
  }
  // The memo is keyed by gid ALONE, so it can only ever hold one flavor per def
  // -- and children are always digested with matching_io_names=true (only the
  // ROOT's boundary is renamable). A port-id-keyed root therefore neither reads
  // nor writes the shared memo: reading it would return the name-keyed digest of
  // the same def, and writing it would hand that port-id digest to a later
  // caller that asked for the name-keyed one. Its children still populate the
  // memo normally, so the sharing that makes the batch form O(nodes) is intact.
  if (matching_io_names) {
    if (auto it = memo.find(g->get_gid()); it != memo.end()) {
      return it->second;  // this def was already digested as some other root's child
    }
  }
  absl::flat_hash_set<hhds::Gid> visiting;
  visiting.insert(g->get_gid());  // catch self-instantiation
  auto d = digest_one(g, resolve, memo, visiting, sub_fold, matching_io_names);
  if (matching_io_names) {
    memo.emplace(g->get_gid(), d);
  }
  return d;
}

Canonical_digest snapshot_digest(hhds::Graph* g) {
  absl::flat_hash_map<hhds::Gid, Canonical_digest> memo;
  absl::flat_hash_set<hhds::Gid> visiting;
  return digest_one(g, {}, memo, visiting, Sub_fold::interface, true, /*snapshot=*/true);
}

}  // namespace livehd::semdiff
