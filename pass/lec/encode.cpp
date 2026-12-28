// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "encode.hpp"

#include <algorithm>
#include <cctype>
#include <concepts>
#include <cstdint>
#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "cell.hpp"
#include "debug_env.hpp"
#include "hhds/attrs/srcid.hpp"
#include "hhds/source_locator.hpp"
#include "hlop/dlop.hpp"
#include "latch_contract.hpp"  // Design_clocks::name_looks_like_clock (the ICG clock-operand disambiguator)
#include "node_util.hpp"
#include "occurrence_materialize.hpp"  // fold_rolled_loop_wrappers
#include "property_types.hpp"          // is_assume_kind -- shared with the asserter, without its query engine
#include "state_match.hpp"

namespace livehd::lec {

using cvc5::Kind;
using cvc5::Sort;
using cvc5::Term;
namespace gu = livehd::graph_util;

bool memory_is_ignored(const hhds::Occurrence_node& n, const std::vector<std::string>& ignored) {
  const std::string hier{n.get_hier_name()};
  const std::string canon = canon_flop_name(hier);
  const auto leaf = [](std::string_view v) {
    auto d = v.rfind('.');
    return std::string(d == std::string_view::npos ? v : v.substr(d + 1));
  };
  const std::string hleaf = leaf(hier);
  const std::string dbg = gu::debug_name(n);  // the spelling the diagnostics print
  for (const auto& want : ignored) {
    if (want == hier || want == canon || want == hleaf || want == dbg || canon_flop_name(want) == canon || leaf(want) == hleaf || leaf(want) == leaf(dbg)) {
      return true;
    }
  }
  return false;
}

// The name `--set formal.ignore_memory=<name>` takes for this memory: the leaf
// of its hierarchical name.
std::string ignore_memory_name(const hhds::Occurrence_node& node) {
  const std::string name{node.get_hier_name()};
  const auto dot = name.rfind('.');
  return name.empty() ? gu::debug_name(node) : (dot == std::string::npos ? name : name.substr(dot + 1));
}

std::string mixed_memory_edge_error(const hhds::Occurrence_node& node, const std::vector<std::string>& ignored) {
  if (gu::type_op_of(node) != Ntype_op::Memory || memory_is_ignored(node, ignored)) {
    return {};
  }
  auto posclk = gu::get_driver_of_sink_name(node, "posclk");
  if (posclk.is_invalid() || !posclk.is_const() || gu::const_of(posclk).to_just_i64() != Ntype::Memory_posclk_mixed) {
    return {};
  }
  const std::string name{node.get_hier_name()};
  const auto suggest = ignore_memory_name(node);
  return std::format(
      "memory '{}' ({}) has PER-PORT clock edge polarity: its ports do not all commit on the same clock edge. "
      "Formal cannot model this schedule. Exclude it with '--set formal.ignore_memory={}', which BLACKBOXES its reads "
      "and excludes its stored contents from the proof",
      name, gu::debug_name(node), suggest);
}

// Keep structural-refusal diagnostics actionable on large generated designs.
// The numeric debug id is useful for one graph instance, but changes after a
// contextual inline.  A surviving signal name and source location let the
// caller map the same cycle back to the emitted RTL in either context.
static std::string diagnostic_node_name(hhds::Graph* g, const hhds::Occurrence_node& node) {
  std::string out = gu::debug_name(node);
  auto name = gu::node_name_of(node);
  if (!name.empty()) {
    out += "[name=" + std::string{name} + "]";
  }
  auto src = node.base_node().attr(hhds::attrs::srcid);
  if (src.has()) {
    auto span = g->source_locator().resolve_span(src.get());
    if (!span.file.empty() || span.start_line) {
      out += "@" + (span.file.empty() ? std::string{"?"} : span.file);
      if (span.start_line) {
        out += ":" + std::to_string(*span.start_line);
      }
    }
  }
  return out;
}

// Walk a clock_pin driver back to the graph INPUT it comes from, hopping only
// the width-mask Get_mask a typed port read picks up. Returns invalid for a
// DERIVED clock (a divider Q, an inverter, a mux, an ICG cone) -- which is the
// signal that this encoder cannot model the element's commit condition, since
// its only gating branches are the ICG fold and the multi-clock detected edge.
// File scope so the flop loop and the memory cut share ONE definition.
// Depth-capped; the value operand of Get_mask/Sext is the lowest sink pid.
//
// BIT TRACKING. A clock is ONE bit of a net, and the peel follows that bit:
// `bit` is the position, in the pin currently held, of the bit the consumer
// detects its edge on (bit 0 of the clock_pin driver). A Get_mask moves it
// (`v[hi:lo]` bit b is v's bit lo+b), And/Or keep it only when the constant
// leaves THAT bit alone, and a Sext keeps it up to the sign position. This
// used to take the `a` operand of every Get_mask without reading the range, so
// `clks[0]` and `clks[1]` both peeled to the whole input `clks`: two clocks
// became one, the design was encoded single-clock, and moving a memory write
// or a flop from clks[0] to clks[1] was PROVEN. Measured on
// tests/equiv/lec/clock_bus_bits and clock_bus_bit_flop. A select whose range
// is not constant (`clks[sel]`) is not a width adjustment at all and stops the
// walk, which every caller treats as a derived (refused) clock.
//
// `keep_bit0`: stop BEFORE a hop that would move the tracked bit off bit 0.
// The shape dispatch (ICG And, Clock_cell) reasons about bit 0 of the operator
// it lands on, so it must never see one reached through a bit select.
template <typename Pin>
static Pin peel_clock_bits(Pin p, int& bit, bool keep_bit0) {
  bit = 0;
  int depth = 0;
  while (!p.is_invalid() && depth < 16) {
    ++depth;
    const auto op = gu::type_op_of(p.get_master_node());
    // MASK-SHAPED And and ZERO-PAD Or are width adjustments, not gates. cgen
    // spells a narrowing as `v & MASK` and a signed/width-preserving pad as
    // `$signed(0) | $signed(v)`. Exactly ONE non-constant operand distinguishes
    // these identities from a real clock gate (`clk & enable`) or derived clock
    // logic. Constants must preserve the tracked bit: set for And, clear for Or.
    //
    // OPERAND WALK (the shape used throughout this file, and both halves are
    // load-bearing): inp_sorted_pins() yields the NODE-AS-PIN (port 0) first and
    // then ascending port order, which is exactly what the retired inp_edges()
    // walked -- the raw inp_pins() list OMITS port 0, where a banked cell's first
    // operand lives, and is unordered, so it would silently drop an operand here.
    // get_driver_pins() is PLURAL because a sink can resolve to more than one
    // driver (a compact loop's carry-in: external seed plus its own carry-out),
    // and the singular reader would drop the seed. One driver == one of the old
    // edges, so a per-edge count stays a per-driver count.
    if (op == Ntype_op::And || op == Ntype_op::Or) {
      Pin data;
      int data_ins = 0;
      bool identity = true;
      for (const auto& sink : p.get_master_node().inp_sorted_pins()) {
        for (const auto& driver : sink.get_driver_pins()) {
          if (driver.is_const()) {
            identity &= livehd::latch_contract::clock_mask_preserves_bit(op, gu::const_of(driver), bit);
            continue;
          }
          ++data_ins;
          data = driver;
        }
      }
      if (data_ins != 1 || !identity || data.is_invalid()) {
        break;
      }
      p = data;
      continue;
    }
    if (op != Ntype_op::Get_mask && op != Ntype_op::Sext) {
      break;
    }
    const auto nbit = livehd::latch_contract::clock_wrapper_source_bit(p.get_master_node(), bit);
    if (!nbit || (keep_bit0 && *nbit != 0)) {
      break;
    }
    auto a = gu::first_value_driver(p.get_master_node());
    if (a.is_invalid()) {
      break;
    }
    p = a;
    bit = *nbit;
  }
  return p;
}

// Peel WIDTH-ONLY wrappers off a clock driver so the shape dispatch below sees
// the operator that actually derives the clock.
//
// Explicit casts and independently inferred hierarchy boundaries can leave a
// width-only Get_mask wrapper between a derived clock expression and its
// consumer. The wrapper changes representation, not the clock's SHAPE, so peel
// it before recognizing an ICG cone. Measured on tests/equiv/mclk_derived,
// which is the identical `<clock> & <enable>` cone the fold exists to handle.
// Only hops that keep the clock on bit 0 (see peel_clock_bits).
template <typename Pin>
static Pin peel_clock_width(Pin p) {
  int bit = 0;
  return peel_clock_bits(p, bit, true);
}

// The clock INPUT a clock driver resolves to, and WHICH BIT of it. Every
// consumer keys the clock by name() -- the bare input name for bit 0, so a
// 1-bit clock keeps its historical key, and `name[bit]` otherwise -- and reads
// its level from that bit alone (Encoder clock_level), never `input != 0`.
template <typename Pin>
struct Clk_root {
  Pin pin;  // the graph input; invalid when the clock is not an input bit
  int bit = 0;
  [[nodiscard]] bool is_invalid() const { return pin.is_invalid(); }
  [[nodiscard]] std::string name() const {
    std::string n{gu::pin_name_of(pin)};
    if (bit != 0) {
      n += "[" + std::to_string(bit) + "]";
    }
    return n;
  }
};

template <typename Pin>
static Clk_root<Pin> resolve_clk_input(Pin p) {
  // ONE definition of "width adjustment", shared with the shape dispatch: strip
  // every wrapper that cannot change the tracked bit (the only bit an edge is
  // detected on), then ask whether what is left is a clock INPUT.
  //
  // This used to peel Get_mask only, and to compare `e.sink.get_port_id() <
  // a.get_port_id()` -- the candidate's SINK pid against the held pin's DRIVER
  // pid, two different numbering spaces. A driver pid is 0 for any
  // single-output node, so once any edge was taken the test read `sink_pid < 0`
  // and whichever edge iterated FIRST won; when that was `mask` the walk landed
  // on the constant and gave up. Both bugs hit the same design: an ICG whose
  // operands arrive through width wrappers resolved to NOTHING and the flop was
  // refused as an unmodellable derived clock. Measured on
  // tests/equiv/mclk_derived, whose golden spells the same cone at native width
  // and always passed -- the asymmetry only shows on a Verilog round trip,
  // where cgen's extra magnitude bit forces the extension in.
  int bit = 0;
  const auto base = peel_clock_bits(p, bit, false);
  if (!gu::is_graph_input_pin(base)) {
    return {};
  }
  if (const int w = gu::real_width(base); bit != 0 && w > 0 && bit >= w) {
    return {};  // a bit past the input: its extension, not a clock bit
  }
  return Clk_root<Pin>{base, bit};
}

// decode a clock_pin driver that is (or reaches, through the
// width-mask wrappers a typed port read picks up) a `Clock_cell`.
//
// Deliberately SEPARATE from resolve_clk_input rather than a hop inside it:
// that function's INVALID answer is the "this clock is derived, refuse" signal
// in four places, so teaching it to see through a gate would silently turn
// every gated element into "on the plain reference clock, ungated" -- the exact
// false PROVEN the guards exist to stop.
template <typename Pin>
struct Clock_cell_use {
  Pin cell;     // the cell's output pin; invalid when there is none
  Pin clk_ref;  // reference clock driver
  Pin en;       // required enable, absent means one
  Pin optional;  // additional guard in the applied implementation
  int div = 1;
  bool invert = false;
};

template <typename Pin>
static Clock_cell_use<Pin> clock_cell_on(Pin p) {
  Clock_cell_use<Pin> r;
  for (int hops = 0; hops < 8 && !p.is_invalid(); ++hops) {
    p = peel_clock_width(p);
    if (gu::is_graph_input_pin(p) || p.is_const()) {
      return r;
    }
    auto n = p.get_master_node();
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Clock_cell) {
      r.cell = p;
      for (const auto& sink : n.inp_sorted_pins()) {
        const auto spid = static_cast<int>(sink.get_port_id());
        for (const auto& driver : sink.get_driver_pins()) {
          switch (spid) {
            case 2: r.clk_ref = driver; break;
            case 3:
              if (driver.is_const()) {
                const auto& dc = gu::const_of(driver);
                r.div = dc.is_just_i64() ? static_cast<int>(dc.to_just_i64()) : 0;
              }
              break;
            case 4 : r.en = driver; break;
            case Ntype::clock_gate_optional_enable_pid: r.optional = driver; break;
            case 6 : r.invert = driver.is_const() && !driver.is_known_false(); break;
            default: break;
          }
        }
      }
      return r;
    }
    if (op != Ntype_op::Get_mask && op != Ntype_op::Set_mask && op != Ntype_op::Sext) {
      return r;
    }
    p = gu::first_value_driver(n);
  }
  return r;
}

// The enable of a spelled-out clock gate on a Memory's clock_pin: `clk & en`
// (width masks peeled) with exactly one operand resolving to a clock input and
// exactly one other non-constant operand. Invalid when the clock is any other
// shape, including an AND of two clocks or of a clock and several enables.
template <typename Pin>
static Pin memory_icg_enable(Pin p) {
  p = peel_clock_width(p);
  if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p) || !resolve_clk_input(p).is_invalid()) {
    return {};
  }
  auto n = p.get_master_node();
  if (gu::type_op_of(n) != Ntype_op::And) {
    return {};
  }
  int clocks = 0;
  Pin en;
  int enables = 0;
  for (const auto& sink : n.inp_sorted_pins()) {
    for (const auto& driver : sink.get_driver_pins()) {
      if (driver.is_const()) {
        if (driver.is_known_false()) {
          return {};  // a clock ANDed with 0 never commits: not an ICG
        }
        continue;
      }
      if (!resolve_clk_input(driver).is_invalid()) {
        ++clocks;
      } else {
        en = driver;
        ++enables;
      }
    }
  }
  return clocks == 1 && enables == 1 ? en : Pin{};
}

// Guard-side classifier for a Memory's clock_pin driver: TRUE iff nothing in
// the clock's shape contradicts the "every write lands once per step" model.
// Acceptable lanes: unconnected, a constant (a tied-off port), a graph clock
// input (via resolve_clk_input), or an opaque instance (a mapped clock-buffer
// cell -- hhds resolves a Sub body only through the graph's OWN library and a
// netlist holds IO-only cell decls, so a cell Sub never flattens here). The
// Set_mask recursion is the load-bearing part: the abc read-back rebuilds a
// signed 1-bit clock_pin as `set_mask(const, mapped-driver)` and chains one
// per port (abc_map.cpp pass 3b), so the buffer Sub the exemption above was
// written for sits BEHIND a Set_mask and the bare master-node test never sees
// it -- that regression refused every ABC-mapped memory under `lhd lec`.
// Ordinary combinational logic in ANY lane (an And, a mux, a divider's Q)
// still returns false, which is the guard's whole point. Depth-capped
// fail-closed: a pathological chain refuses rather than recursing away.
template <typename Pin>
static bool memory_clock_shape_ok(Pin p, int depth = 0) {
  if (depth > 64) {
    return false;
  }
  if (p.is_invalid() || p.is_const()) {
    return true;
  }
  if (!resolve_clk_input(p).is_invalid()) {
    return true;
  }
  auto n = p.get_master_node();
  const auto op = gu::type_op_of(n);
  if (op == Ntype_op::Sub) {
    // A clock BUFFER/inverter is one cell input (the clock) and is transparent
    // to "every write lands once per step". A clock GATE is not: it is the same
    // opaque Sub with an EXTRA enable input, and accepting it models a gated
    // memory as if it were written unconditionally -- a false PROVEN against a
    // reference that writes every cycle. That distinction is the only thing
    // separating them here (the cell body never flattens: hhds resolves a Sub
    // only through the graph's OWN library and a netlist holds IO-only cell
    // decls), so count the non-constant inputs and refuse anything with a
    // second one. Constants are tie-offs, not enables.
    int data_ins = 0;
    for (const auto& sink : n.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        if (!driver.is_const()) {
          ++data_ins;
        }
      }
    }
    return data_ins <= 1;
  }
  // A WIDTH MASK on the clock, not a clock gate. cgen emits every net read as
  // `net & MASK`, so routing a design out to Verilog and back turns a plain
  // `.clk(clock)` port binding into `And(clock, 1'h1)` -- and the memory inside
  // tech/rtl/cgen_memory_*.v (the graph Memory cell's own Verilog body, which
  // every emitted design instantiates) is reached through exactly that edge. A
  // non-zero constant ANDed with a 1-bit clock is the identity, so the shape
  // stays legal; recurse into the single data operand.
  //
  // TWO data operands is a real clock GATE (`clk & enable`) and is still
  // refused here, for the same reason the Sub arm refuses a two-input cell:
  // that shape belongs to the clock-cell path, which turns it into a write
  // ENABLE, and silently accepting it here would model a gated memory as if it
  // were written every cycle.
  if (op == Ntype_op::And) {
    Pin data;
    int data_ins = 0;
    for (const auto& sink : n.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        if (driver.is_const()) {
          if (gu::const_of(driver).is_known_false()) {
            return false;  // `clk & 0` is a constant, not a clock
          }
          continue;
        }
        ++data_ins;
        data = driver;
      }
    }
    if (data_ins != 1) {
      return false;
    }
    return memory_clock_shape_ok(data, depth + 1);
  }
  if (op != Ntype_op::Set_mask) {
    return false;
  }
  for (const auto& sink : n.inp_sorted_pins()) {
    for (const auto& driver : sink.get_driver_pins()) {
      if (!memory_clock_shape_ok(driver, depth + 1)) {
        return false;
      }
    }
  }
  return true;
}

// The clock INPUT a state element's clock_pin driver stands for: the input
// itself (through width wrappers), or the `clk_ref` of a recognized Clock_cell
// on one. Invalid for anything else (a derived clock, a constant, a mapped
// clock-buffer Sub).
//
// The Clock_cell hop is what makes the CENSUS see a gated domain: a flop or
// memory on `Clock_cell(clk_b, en)` beside plain flops on `clk_a` is a
// two-clock design, and counting only bare inputs encoded it as single-clock
// -- every step a commit of BOTH domains, clk_b conflated with clk_a.
template <typename Pin>
static Clk_root<Pin> clock_root_input(Pin d) {
  if (auto ci = resolve_clk_input(d); !ci.is_invalid()) {
    return ci;
  }
  if (auto cc = clock_cell_on(d); !cc.cell.is_invalid()) {
    return resolve_clk_input(cc.clk_ref);
  }
  return {};
}

template <typename Pin>
static std::optional<std::pair<std::string, int>> clock_input_bit_impl(const Pin& driver) {
  if (driver.is_invalid()) {
    return std::nullopt;
  }
  const auto ci = resolve_clk_input(driver);
  if (ci.is_invalid()) {
    return std::nullopt;
  }
  return std::make_pair(std::string{gu::pin_name_of(ci.pin)}, ci.bit);
}

std::optional<std::pair<std::string, int>> clock_input_bit(const hhds::Occurrence_pin& driver) { return clock_input_bit_impl(driver); }

std::optional<std::pair<std::string, int>> clock_input_bit(const hhds::Pin_class& driver) { return clock_input_bit_impl(driver); }

std::optional<std::string> flop_clock_input(const hhds::Occurrence_node& node) {
  for (const auto& sink : node.inp_sorted_pins()) {
    if (sink.get_port_id() != Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")) {
      continue;
    }
    for (const auto& driver : sink.get_driver_pins()) {
      if (auto ci = clock_root_input(driver); !ci.is_invalid()) {
        return ci.name();
      }
      break;  // first driver of the clock_pin sink == the first edge the old walk saw
    }
    break;  // that `break` left the WHOLE walk
  }
  return std::nullopt;
}

// A Memory's clock lanes (see encode.hpp Memory_clocks). One clock sink
// clocks EVERY port; with several, port `p` is clocked by sink
// `p*Memory_port_stride + clock_pin` -- the same rule tolg's mem_clock_users
// and cgen's per-port wrapper apply.
Memory_clocks memory_clocks(const hhds::Occurrence_node& node) {
  constexpr auto stride = static_cast<int>(Ntype::Memory_port_stride);
  const auto ck_pid = static_cast<int>(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin"));
  const auto typ_pid = static_cast<int>(Ntype::get_sink_pid(Ntype_op::Memory, "type"));
  Memory_clocks r;
  int n_sinks = 0;
  for (const auto& sink : node.inp_sorted_pins()) {
    const auto raw = static_cast<int>(sink.get_port_id());
    if (raw == typ_pid) {
      for (const auto& driver : sink.get_driver_pins()) {
        if (driver.is_const() && gu::const_of(driver).is_just_i64() && gu::const_of(driver).to_just_i64() == 2) {
          r.comb = true;
        }
      }
      continue;
    }
    if (raw % stride != ck_pid) {
      continue;
    }
    ++n_sinks;
    bool any_driver = false;
    bool any_live = false;
    for (const auto& driver : sink.get_driver_pins()) {
      if (driver.is_invalid()) {
        continue;
      }
      any_driver = true;
      if (driver.is_const()) {
        continue;  // a tied-off (idle) port clock never ticks
      }
      any_live = true;
      auto ci = clock_root_input(driver);
      if (ci.is_invalid()) {
        r.unresolved = true;
        continue;
      }
      auto [it, fresh] = r.lanes.try_emplace(raw / stride, Memory_clocks::Lane{ci.name(), ci.pin, ci.bit});
      if (!fresh && it->second.name != ci.name()) {
        r.unresolved = true;  // two drivers on one clock sink naming different inputs
      }
    }
    if (any_driver) {
      r.sinks.insert(raw / stride);
    }
    if (any_driver && !any_live) {
      r.tied_off.insert(raw / stride);
    }
  }
  r.single = n_sinks <= 1;
  return r;
}

// The census scope of design_clock_inputs, decided per DEFINITION (each body
// is read once, whatever its instance count): the definitions the census must
// descend are the ones holding state (a Flop or a Memory, transitively) and
// the ones a clock may pass THROUGH -- an output reachable from an input or a
// Clock_cell over the only cells the clock walks peel (And/Or masks,
// Get_mask/Set_mask/Sext, Clock_cell, a transparent child). Every other
// instance is made opaque: neither the census nor a clock walk can learn
// anything inside it, so the result is the full occurrence walk's, at the cost
// of the state-bearing part only (a gate-level netlist whose flops are
// library cells has none: the census returns at once). Collapsed (proven)
// definitions stay opaque as before. `any_state` says whether there is
// anything to count at all.
namespace {
ankerl::unordered_dense::set<hhds::Gid> clock_census_scope(hhds::Graph* g, const absl::flat_hash_map<std::string, bool>* collapse_defs, bool& any_state) {
  struct Info {
    bool state = false;        // holds a Flop/Memory, here or below
    bool transparent = false;  // a clock may pass from an input to an output
    bool opaque = false;       // collapsed (proven) definition
  };
  absl::flat_hash_map<hhds::Gid, Info> info;
  ankerl::unordered_dense::set<hhds::Gid> scope;  // opaque gids
  // Post-order over the definition DAG (explicit stack: deep hierarchies).
  struct Frame {
    std::shared_ptr<hhds::Graph> def;
    hhds::Graph* raw;
    bool expanded;
  };
  auto is_collapsed = [&](const hhds::Node_class& sn) {
    auto sio = sn.get_subnode_io();
    return collapse_defs != nullptr && sio != nullptr && collapse_defs->count(std::string(sio->get_name())) > 0;
  };
  // Through the peeled cells from a definition output, does the walk reach an
  // input (or a Clock_cell, whose clk_ref the census follows)?
  auto transparent = [&](hhds::Graph* d) {
    auto dio = d->get_io();
    if (dio == nullptr) {
      return false;
    }
    std::vector<hhds::Pin_class> stk;
    absl::flat_hash_set<hhds::Class_index> seen;
    for (const auto& decl : dio->get_output_pin_decls()) {
      auto spin = d->get_output_pin(decl.name);
      if (spin.is_invalid()) {
        continue;
      }
      for (const auto& drv : spin.get_driver_pins()) {
        stk.push_back(drv);
      }
    }
    while (!stk.empty()) {
      auto p = stk.back();
      stk.pop_back();
      if (p.is_invalid() || p.is_const() || !seen.insert(p.get_class_index()).second) {
        continue;
      }
      if (gu::is_graph_input_pin(p)) {
        return true;
      }
      auto n = p.get_master_node();
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Clock_cell) {
        return true;
      }
      if (op == Ntype_op::Sub) {
        const auto it = info.find(n.get_subnode_gid());
        if (it == info.end() || !it->second.transparent || it->second.opaque) {
          continue;
        }
      } else if (op != Ntype_op::And && op != Ntype_op::Or && op != Ntype_op::Get_mask && op != Ntype_op::Set_mask && op != Ntype_op::Sext) {
        continue;
      }
      for (const auto& sink : n.inp_sorted_pins()) {
        for (const auto& drv : sink.get_driver_pins()) {
          stk.push_back(drv);
        }
      }
    }
    return false;
  };
  std::vector<Frame> stk{
      {nullptr, g, false}
  };
  info[g->get_gid()];
  absl::flat_hash_set<hhds::Gid> done;
  while (!stk.empty()) {
    auto& fr = stk.back();
    if (done.contains(fr.raw->get_gid())) {
      stk.pop_back();  // reached again through another parent before this frame ran
      continue;
    }
    if (!fr.expanded) {
      fr.expanded = true;
      hhds::Graph* d = fr.raw;  // `fr` dangles once a child is pushed
      for (auto sn : d->body().nodes()) {
        if (gu::type_op_of(sn) != Ntype_op::Sub) {
          continue;
        }
        const auto gid = sn.get_subnode_gid();
        if (done.contains(gid) || info[gid].opaque) {
          continue;
        }
        if (is_collapsed(sn)) {
          info[gid].opaque = true;
          continue;
        }
        if (auto child = sn.get_subnode_graph()) {
          auto* raw = child.get();
          stk.push_back({std::move(child), raw, false});
        } else {
          done.insert(gid);  // body-less: nothing inside to count or to pass through
        }
      }
      continue;
    }
    hhds::Graph* d = fr.raw;
    stk.pop_back();
    auto& di = info[d->get_gid()];
    for (auto n : d->body().nodes()) {
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Flop || op == Ntype_op::Memory) {
        di.state = true;
      } else if (op == Ntype_op::Sub) {
        if (auto it = info.find(n.get_subnode_gid()); it != info.end() && !it->second.opaque && it->second.state) {
          di.state = true;
        }
      }
      if (di.state) {
        break;
      }
    }
    di.transparent = transparent(d);
    done.insert(d->get_gid());
  }
  any_state = info[g->get_gid()].state;
  for (const auto& [gid, i] : info) {
    if (gid != g->get_gid() && (i.opaque || (!i.state && !i.transparent))) {
      scope.insert(gid);
    }
  }
  return scope;
}
}  // namespace

absl::flat_hash_set<std::string> design_clock_inputs(hhds::Graph* g, const absl::flat_hash_map<std::string, bool>* collapse_defs) {
  bool any_state = false;
  const auto opaque = clock_census_scope(g, collapse_defs, any_state);
  absl::flat_hash_set<std::string> names;
  if (!any_state) {
    return names;
  }
  // Order-free set: the STREAMING occurrence walk, never the forward order
  // (a topological sort resolving every sink of every occurrence: >80 min and
  // 25 GB on the cva6 netlist before any deadline was armed).
  for (auto node : g->occurrences(opaque.empty() ? nullptr : &opaque).nodes()) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Flop) {
      if (auto ci = flop_clock_input(node)) {
        names.insert(std::move(*ci));
      }
    } else if (op == Ntype_op::Memory && node.has_out_edges()) {
      // The encoder's memory walk uses the same predicate (has_out_edges), so
      // the census and the per-design multi-clock decision count the same set.
      if (auto mcl = memory_clocks(node); !mcl.comb) {
        for (const auto& [port, lane] : mcl.lanes) {
          names.insert(lane.name);
        }
      }
    }
  }
  return names;
}

// Stable 1:1 cut-point key for a state cell (Flop), used to put corresponding
// registers of the two designs in correspondence. The REGISTER NAME is the
// primary key: both front-ends preserve the RTL name (yosys-slang on the pin,
// native slang now stamps it in tolg), whereas they anchor the srcid to
// different source constructs (native -> the declaration, yosys -> the
// always_ff assignment) so the source span does NOT match across readers. The
// span is the fallback for an unnamed flop (a pass-inserted pipeline stage),
// then the node id (an unmatchable per-design fallback -> a sound Unknown).
//
// The name is normalized: a leading "$...$" yosys decoration (e.g.
// "$driver$cnt_q") and a trailing "___ssa_N" SSA suffix are stripped so the two
// readers' spellings of the same register collapse to one key.
static std::string normalize_reg_name(std::string_view raw) { return gu::logical_hier_name(livehd::state_match::undecorated_name(raw)); }

// A ROLLED comptime loop (compile.unroll=false, the default) is ONE replicated
// `__loop<n>` Sub named `u_loop_<n>` (upass_runner.cpp: plan.inst), and hhds
// spells its k-th occurrence `u_loop_<n>__li<k>` (format_occurrence_path,
// Occurrence_name_policy::loop_prefix "__li"; k = the per-parent running
// ordinal). The UNROLLED lowering of the SAME source stamps the k-th body
// copy's instances `<lhs>__li<k>` (loop_inst_suffix) with no wrapper level, over
// the same ordinal space (sibling loops continue numbering, nested loops restart
// per parent: next_loop_ordinal_bases_ mirrors hhds). Dropping the wrapper
// segment and carrying its tag(s) onto the next path segment therefore maps the
// rolled spelling onto the unrolled one EXACTLY:
//   u_loop_0__li1.lane_q.acc           -> lane_q__li1.acc
//   u_loop_1__li2.lane_r.acc           -> lane_r__li2.acc    (second sibling loop)
//   u_loop_0__li0.u_loop_0__li1.t.acc  -> t__li0__li1.acc    (nested)
//   u_loop_0__li0.t__li1.acc           -> t__li0__li1.acc    (inner loop unrolled in the rolled body)
// The tags are outermost first (loop_iter_ordinals_), so a carried wrapper tag
// goes BEFORE the segment's own `__li` tags, which an inner loop stamped.
// Applied to BOTH designs (rolled-vs-rolled keeps pairing). It is only a
// correspondence HYPOTHESIS, like any equal-name pair: the inductive step and
// the reset-equality precondition still have to prove it, so a wrong fold can
// fail to pair, never false-prove. A wrapper that is the LAST segment (the
// `__loop<n>` box instance itself) is left as-is: nothing to fold onto.
// The fold itself is shared with synthesis: graph_util::fold_rolled_loop_wrappers
// (graph/occurrence_materialize.hpp).

std::string canon_flop_name(std::string_view hier_name) {
  std::string s = normalize_reg_name(hier_name);
  // Pyrope backticks and Verilog's leading backslash quote identifiers but are
  // not part of their RTL names. After an instance prefix is attached, the
  // latter can appear in the middle of a hierarchical name
  // (`csrMod\_Mhpmevent10_0` versus `csrMod_Mhpmevent10_0`).
  s.erase(std::remove(s.begin(), s.end(), '`'), s.end());
  s.erase(std::remove(s.begin(), s.end(), '\\'), s.end());
  // Rolled-loop wrapper levels -> the unrolled spelling (see the helpers above).
  s = gu::fold_rolled_loop_wrappers(s);
  // ".reg_" (the CIRCT single-field stage-register flop name) -> "_" first, so the
  // collapse survives the generic "." -> "_" flatten that follows. (A register file
  // bank "registers.regs_7" has ".regs_", not ".reg_", so it is left for the dot
  // flatten -> "registers_regs_7", which the bank detector then splits on "_<idx>".)
  for (std::string::size_type p = s.find(".reg_"); p != std::string::npos; p = s.find(".reg_", p)) {
    s.replace(p, 5, "_");
  }
  std::replace(s.begin(), s.end(), '.', '_');
  return s;
}

std::string flop_state_key(const hhds::Graph& g, const hhds::Node_class& node) {
  auto pn = gu::pin_name_of(node.get_driver_pin(0));
  if (pn.empty()) {
    pn = gu::node_name_of(node);
  }
  if (auto nm = normalize_reg_name(pn); !nm.empty()) {
    return std::string("\x01n:") + nm;
  }
  auto ref = node.attr(hhds::attrs::srcid);
  if (ref.has()) {
    auto span = g.source_locator().resolve_span(ref.get());
    if (!span.file.empty()) {
      return std::format("\x01s:{}-{}@{}", span.start_byte.value_or(0), span.end_byte.value_or(0), span.file);
    }
  }
  return std::string("\x01f:") + std::to_string(static_cast<uint64_t>(node.get_debug_nid()));
}

namespace {

// Bit-vector constant that always fits the requested width: cvc5 requires the
// value to be < 2^width, so mask the low `width` bits (this also yields the
// correct two's-complement encoding for negative i64 inputs).
Term bv_const(cvc5::TermManager& tm, int width, uint64_t val) {
  if (width < 64) {
    val &= (uint64_t{1} << width) - 1;
  }
  return tm.mkBitVector(static_cast<uint32_t>(width), val);
}

// Indexed bit-vector slice a[hi:lo] (inclusive), via mkOp(BITVECTOR_EXTRACT).
Term bv_extract(cvc5::TermManager& tm, const Term& t, int hi, int lo) {
  auto op = tm.mkOp(Kind::BITVECTOR_EXTRACT, {static_cast<uint32_t>(hi), static_cast<uint32_t>(lo)});
  return tm.mkTerm(op, {t});
}

// Selector test for one arm of an indexed Mux.
Term mux_arm_cond(cvc5::TermManager& tm, const Term& sel, int sel_width, int k) {
  return tm.mkTerm(Kind::EQUAL, {sel, bv_const(tm, sel_width, static_cast<uint64_t>(k))});
}

}  // namespace

// Extend / truncate a value to exactly `width` bits.
Term fit_to(cvc5::TermManager& tm, const Val& v, int width) {
  if (v.width == width) {
    return v.term;
  }
  if (width < v.width) {
    return bv_extract(tm, v.term, width - 1, 0);  // truncate low bits
  }
  uint32_t d = static_cast<uint32_t>(width - v.width);
  auto op = tm.mkOp(v.is_signed ? Kind::BITVECTOR_SIGN_EXTEND : Kind::BITVECTOR_ZERO_EXTEND, {d});
  return tm.mkTerm(op, {v.term});
}

static int comparison_width(const Val& a, const Val& b) { return std::max(a.width + (!a.is_signed && b.is_signed), b.width + (!b.is_signed && a.is_signed)); }

Term vals_equal(cvc5::TermManager& tm, const Val& a, const Val& b) {
  // Compare integer values. Mixed signs require room for the unsigned operand's leading zero.
  const int width = comparison_width(a, b);
  return tm.mkTerm(Kind::EQUAL, {fit_to(tm, a, width), fit_to(tm, b, width)});
}

// Associative value folds. Each operand extends by its own sign. A signed Or
// padding an unstamped pin carries its sign through to downstream widening.
Val encode_fold(cvc5::TermManager& tm, Ntype_op op, const std::vector<Val>& operands, int width, bool result_signed, bool unsized) {
  Kind kind;
  switch (op) {
    case Ntype_op::And : kind = Kind::BITVECTOR_AND; break;
    case Ntype_op::Or  : kind = Kind::BITVECTOR_OR; break;
    case Ntype_op::Xor : kind = Kind::BITVECTOR_XOR; break;
    case Ntype_op::Mult: kind = Kind::BITVECTOR_MULT; break;
    default            : throw std::logic_error("expected bitwise fold or product");
  }
  Term result;
  for (const auto& v : operands) {
    auto t = fit_to(tm, v, width);
    result = result.isNull() ? t : tm.mkTerm(kind, {result, t});
  }
  if (result.isNull()) {
    result = bv_const(tm, width, op == Ntype_op::Mult ? 1 : 0);
    if (op == Ntype_op::And) {
      result = tm.mkTerm(Kind::BITVECTOR_NOT, {result});
    }
  } else if (op == Ntype_op::Or && unsized) {
    result_signed |= std::ranges::all_of(operands, [](const Val& v) { return v.is_signed; });
  }
  return {result, width, result_signed};
}

// Compare all operands for EQ, or every cross-bank pair for LT/GT. A single
// EQ driver represents EQ(x,x) after graph edge deduplication.
Term encode_comparison(cvc5::TermManager& tm, Ntype_op op, const std::vector<Val>& lhs, const std::vector<Val>& rhs) {
  Term result;
  auto require = [&](const Term& predicate) { result = result.isNull() ? predicate : tm.mkTerm(Kind::AND, {result, predicate}); };
  if (op == Ntype_op::EQ) {
    for (size_t i = 1; i < lhs.size(); ++i) {
      require(vals_equal(tm, lhs.front(), lhs[i]));
    }
    if (lhs.size() == 1) {
      return tm.mkBoolean(true);
    }
  } else {
    for (const auto& a : lhs) {
      for (const auto& b : rhs) {
        const bool signed_cmp = a.is_signed || b.is_signed;
        const int width = comparison_width(a, b);
        const auto cmp
            = op == Ntype_op::LT ? (signed_cmp ? Kind::BITVECTOR_SLT : Kind::BITVECTOR_ULT) : (signed_cmp ? Kind::BITVECTOR_SGT : Kind::BITVECTOR_UGT);
        require(tm.mkTerm(cmp, {fit_to(tm, a, width), fit_to(tm, b, width)}));
      }
    }
  }
  return result;
}

Term encode_count(cvc5::TermManager& tm, Ntype_op op, const std::vector<Val>& inputs, int count, int width) {
  auto result = bv_const(tm, width, 0);
  if (count <= 0) {
    return result;
  }
  if (inputs.empty()) {
    return {};
  }
  const auto bits = fit_to(tm, inputs.front(), count);
  for (int i = 0; i < count; ++i) {
    const auto lane = bv_extract(tm, bits, i, i);
    result = tm.mkTerm(op == Ntype_op::Rxor ? Kind::BITVECTOR_XOR : Kind::BITVECTOR_ADD, {result, fit_to(tm, Val{lane, 1, false}, width)});
  }
  return result;
}

Term encode_shift(cvc5::TermManager& tm, const Val& data, const Val& amount, int width, bool left) {
  // The amount is unsigned and self-determined. Preserve its high bits even
  // when the destination is narrow, so an overshift cannot wrap to a small count.
  const int wide = std::max({data.width, amount.width, width, 1});
  const auto kind = left ? Kind::BITVECTOR_SHL : (data.is_signed ? Kind::BITVECTOR_ASHR : Kind::BITVECTOR_LSHR);
  auto shifted = tm.mkTerm(kind, {fit_to(tm, data, wide), fit_to(tm, Val{amount.term, amount.width, false}, wide)});
  return fit_to(tm, Val{shifted, wide, data.is_signed}, width);
}

Div_result encode_div(cvc5::TermManager& tm, const Val& a, const Val& b, int width, bool remainder, const Term& undefined) {
  // Divide at operand width even when the inferred result is narrow. The sign
  // of the operands selects the operation. SREM has the dividend's sign.
  const bool signed_math = a.is_signed || b.is_signed;
  const int wide = std::max({width, a.width + (signed_math && !a.is_signed), b.width + (signed_math && !b.is_signed)});
  const auto av = fit_to(tm, a, wide);
  const auto bv = fit_to(tm, b, wide);
  const auto kind = remainder ? (signed_math ? Kind::BITVECTOR_SREM : Kind::BITVECTOR_UREM) : (signed_math ? Kind::BITVECTOR_SDIV : Kind::BITVECTOR_UDIV);
  const auto by_zero = tm.mkTerm(Kind::EQUAL, {bv, bv_const(tm, wide, 0)});
  const auto value = fit_to(tm, Val{tm.mkTerm(kind, {av, bv}), wide, signed_math}, width);
  return {tm.mkTerm(Kind::ITE, {by_zero, undefined.isNull() ? bv_const(tm, width, 0) : undefined, value}), by_zero};
}

Sort Encoder::bv(int width) { return tm_.mkBitVectorSort(width < 1 ? 1 : width); }

Term Encoder::fit(const Val& v, int width) { return fit_to(tm_, v, width); }

Term fit_x_mask_to(cvc5::TermManager& tm, const Val& v, int width) {
  if (v.x_mask.isNull() || v.width == width) {
    return v.x_mask;
  }
  if (width < v.width) {
    return bv_extract(tm, v.x_mask, width - 1, 0);
  }
  uint32_t d = static_cast<uint32_t>(width - v.width);
  // sign-extension replicates the top VALUE bit, so the copies are unknown iff
  // that bit is unknown (replicate the undef msb); zero-extension appends
  // known-0 bits (zero-extend the plane).
  auto op = tm.mkOp(v.is_signed ? Kind::BITVECTOR_SIGN_EXTEND : Kind::BITVECTOR_ZERO_EXTEND, {d});
  return tm.mkTerm(op, {v.x_mask});
}

Term free_x_bits(cvc5::TermManager& tm, const Val& v, const Term& fresh) {
  return tm.mkTerm(Kind::BITVECTOR_OR, {v.term, tm.mkTerm(Kind::BITVECTOR_AND, {fresh, v.x_mask})});
}

namespace {

// Exact X plane for a constant-mask Get_mask (bit EXTRACT), or a null Term when
// the shape is anything else (caller then falls back to the conservative
// whole-value smear).
//
// Unknowns are POSITIONAL, so the plane must be sliced exactly the way the value
// is: the window's own bits, extended above `a`'s stored width the way `fit`
// extends the value. Smearing instead marks every extracted bit unknown, which
// makes an output assembled out of such slices compare NOTHING -- a vacuous
// PROVEN. This is `//pass/lec:lec_combarray_test`'s corrupted chunk: the golden's
// `'0` fill leaves the packed bus partially X, so slicing it used to hand the
// miter a fully don't-care 128-bit `dout` even though the differing bits are in
// a fully known window.
Term exact_get_mask_x_plane(cvc5::TermManager& tm, const hhds::Occurrence_node& node, Ntype_op op, const std::vector<Val>& a_in, int width) {
  if (op != Ntype_op::Get_mask || a_in.empty()) {
    return Term();
  }
  const Val& a = a_in.front();
  if (a.x_mask.isNull()) {
    return Term();  // `a` is fully known; the plane can only come from the mask pin
  }
  const auto range = gu::bit_range(node);
  if (!range) {
    return Term();
  }
  const auto [rb, re] = *range;
  Term axw = re > a.width ? fit_x_mask_to(tm, a, re) : a.x_mask;
  if (axw.isNull()) {
    return Term();
  }
  Term slice = bv_extract(tm, axw, re - 1, rb);
  return fit_x_mask_to(tm, Val{slice, re - rb, /*is_signed=*/false, slice}, width);
}

// A plane that marks no bit whatever the inputs are: none, or the constant 0.
bool never_unknown(const Term& x) { return x.isNull() || (x.isBitVectorValue() && !x.getBitVectorValue(2).contains('1')); }

Term any_bit(cvc5::TermManager& tm, const Term& bits, int width) { return tm.mkTerm(Kind::DISTINCT, {bits, bv_const(tm, std::max(1, width), 0)}); }

// The bits of `v` that are one whatever its unknown bits are.
Term known_ones(cvc5::TermManager& tm, const Val& v) { return tm.mkTerm(Kind::BITVECTOR_AND, {v.term, tm.mkTerm(Kind::BITVECTOR_NOT, {v.x_mask})}); }

// A condition (any bit set) that the unknown bits of `v` decide. A known one already makes it true.
Term unknown_level(cvc5::TermManager& tm, const Val& v) {
  return tm.mkTerm(Kind::AND, {any_bit(tm, v.x_mask, v.width), tm.mkTerm(Kind::NOT, {any_bit(tm, known_ones(tm, v), v.width)})});
}

// When a clocked cell commits. `on` reads the reference's unknown bits as their value; the cell commits for sure when
// `surely`, and only `possibly` otherwise (both null: `on` is exact). A null `on` commits every step.
struct Commit_level {
  Term on;
  Term surely;
  Term possibly;

  void require(cvc5::TermManager& tm, const Commit_level& other) {
    if (other.on.isNull()) {
      return;
    }
    if (on.isNull()) {
      *this = other;
      return;
    }
    if (!surely.isNull() || !other.surely.isNull()) {
      surely = tm.mkTerm(Kind::AND, {surely.isNull() ? on : surely, other.surely.isNull() ? other.on : other.surely});
      possibly = tm.mkTerm(Kind::AND, {possibly.isNull() ? on : possibly, other.possibly.isNull() ? other.on : other.possibly});
    }
    on = tm.mkTerm(Kind::AND, {on, other.on});
  }

  // Whether the cell commits is unknown. Null = never.
  [[nodiscard]] Term unknown(cvc5::TermManager& tm) const {
    return surely.isNull() ? Term{} : tm.mkTerm(Kind::AND, {possibly, tm.mkTerm(Kind::NOT, {surely})});
  }
};

// The level of a clock-gate enable: any bit set.
Commit_level gate_level(cvc5::TermManager& tm, const Val& v) {
  Commit_level level{.on = any_bit(tm, v.term, v.width)};
  if (!never_unknown(v.x_mask)) {
    level.surely = any_bit(tm, known_ones(tm, v), v.width);
    level.possibly = any_bit(tm, tm.mkTerm(Kind::BITVECTOR_OR, {v.term, v.x_mask}), v.width);
  }
  return level;
}

// A plane of `width` bits for `v`, null when it marks no bit.
Term plane_of(cvc5::TermManager& tm, const Val& v, int width) { return never_unknown(v.x_mask) ? Term{} : fit_x_mask_to(tm, v, width); }

Term or_planes(cvc5::TermManager& tm, const Term& a, const Term& b) { return a.isNull() ? b : b.isNull() ? a : tm.mkTerm(Kind::BITVECTOR_OR, {a, b}); }

Term select_plane(cvc5::TermManager& tm, const Term& on, const Term& a, const Term& b, int width) {
  if (a == b) {
    return a;
  }
  const Term zero = bv_const(tm, width, 0);
  return tm.mkTerm(Kind::ITE, {on, a.isNull() ? zero : a, b.isNull() ? zero : b});
}

// The unknown bits of a value that is `a` or `b`: a bit both know and agree on is known.
Term either_plane(cvc5::TermManager& tm, const Term& a, const Term& a_x, const Term& b, const Term& b_x) {
  const Term open = or_planes(tm, a_x, b_x);
  return a == b ? open : or_planes(tm, open, tm.mkTerm(Kind::BITVECTOR_XOR, {a, b}));
}

// X plane of a mux: the plane of the selected arm. With an unknown selector several arms are possible, and a bit is
// known when all of them have it known and equal. `value` is the encoded result, which is one of the possible arms.
Term mux_x_plane(cvc5::TermManager& tm, const Val& sel, const std::vector<Val>& arms, const Term& value, int width) {
  const int last = static_cast<int>(arms.size()) - 1;
  Term plane = plane_of(tm, arms.back(), width);
  for (int k = last - 1; k >= 0; --k) {
    plane = select_plane(tm, mux_arm_cond(tm, sel.term, sel.width, k), plane_of(tm, arms[static_cast<size_t>(k)], width), plane, width);
  }
  if (never_unknown(sel.x_mask) || last == 0) {
    return plane;
  }
  if (last == 1) {
    // A known one in a wider selector already picks the last arm.
    const Term unknown = sel.width == 1 ? any_bit(tm, sel.x_mask, 1) : unknown_level(tm, sel);
    const Term merged = either_plane(tm, fit_to(tm, arms[0], width), plane_of(tm, arms[0], width), fit_to(tm, arms[1], width), plane_of(tm, arms[1], width));
    return select_plane(tm, unknown, merged, plane, width);
  }
  const Term zero = bv_const(tm, width, 0);
  const Term known = tm.mkTerm(Kind::BITVECTOR_NOT, {sel.x_mask});
  const Term highest = tm.mkTerm(Kind::BITVECTOR_OR, {sel.term, sel.x_mask});
  Term merged;
  for (int k = 0; k <= last; ++k) {
    if (sel.width < 31 && (k >> sel.width) != 0) {
      break;  // the selector cannot hold it
    }
    const Term index = bv_const(tm, sel.width, static_cast<uint64_t>(k));
    // Every index past the end selects the last arm too.
    const Term possible
        = k == last
              ? tm.mkTerm(Kind::BITVECTOR_UGE, {highest, index})
              : tm.mkTerm(Kind::NOT, {any_bit(tm, tm.mkTerm(Kind::BITVECTOR_AND, {tm.mkTerm(Kind::BITVECTOR_XOR, {sel.term, index}), known}), sel.width)});
    const auto& arm = arms[static_cast<size_t>(k)];
    merged = or_planes(tm, merged, tm.mkTerm(Kind::ITE, {possible, either_plane(tm, fit_to(tm, arm, width), plane_of(tm, arm, width), value, {}), zero}));
  }
  return select_plane(tm, any_bit(tm, sel.x_mask, sel.width), merged, plane, width);
}

// X plane of a shift: the plane moves with the bits. Only an unknown amount makes the whole result unknown.
Term shift_x_plane(cvc5::TermManager& tm, const Val& data, const std::vector<Val>& amounts, int width, bool left) {
  Term plane;
  Term unknown;
  if (!never_unknown(data.x_mask)) {
    const Val bits{data.x_mask, data.width, data.is_signed};
    for (const auto& amount : amounts) {
      const Term moved = encode_shift(tm, bits, amount, width, left);
      plane = plane.isNull() ? moved : tm.mkTerm(Kind::BITVECTOR_OR, {plane, moved});
    }
    if (plane.isNull()) {
      plane = fit_to(tm, bits, width);
    }
  }
  for (const auto& amount : amounts) {
    if (!never_unknown(amount.x_mask)) {
      const Term any = any_bit(tm, amount.x_mask, amount.width);
      unknown = unknown.isNull() ? any : tm.mkTerm(Kind::OR, {unknown, any});
    }
  }
  if (plane.isNull()) {
    plane = bv_const(tm, width, 0);
  }
  return unknown.isNull() ? plane : tm.mkTerm(Kind::ITE, {unknown, tm.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm, width, 0)}), plane});
}

// When the one-bit result of a comparison or an or-reduction is unknown: some operand bit is, and the known bits do not
// decide it. Null when it never is.
Term predicate_unknown(cvc5::TermManager& tm, Ntype_op op, const std::vector<Val>& operands) {
  Term unknown;
  Term decided;
  const auto either = [&](Term& acc, const Term& t) { acc = acc.isNull() ? t : tm.mkTerm(Kind::OR, {acc, t}); };
  for (const auto& v : operands) {
    if (never_unknown(v.x_mask)) {
      if (op == Ntype_op::Ror) {
        either(decided, any_bit(tm, v.term, v.width));
      }
      continue;
    }
    either(unknown, any_bit(tm, v.x_mask, v.width));
    if (op == Ntype_op::Ror) {
      either(decided, any_bit(tm, known_ones(tm, v), v.width));
    }
  }
  if (unknown.isNull()) {
    return unknown;
  }
  if (op == Ntype_op::EQ) {
    // Two operands that differ in a bit both know are not equal.
    for (size_t k = 1; k < operands.size(); ++k) {
      const auto& a = operands.front();
      const auto& b = operands[k];
      const int w = comparison_width(a, b);
      const Term open = or_planes(tm, plane_of(tm, a, w), plane_of(tm, b, w));
      const Term differ = tm.mkTerm(Kind::BITVECTOR_XOR, {fit_to(tm, a, w), fit_to(tm, b, w)});
      either(decided, any_bit(tm, open.isNull() ? differ : tm.mkTerm(Kind::BITVECTOR_AND, {differ, tm.mkTerm(Kind::BITVECTOR_NOT, {open})}), w));
    }
  }
  return decided.isNull() ? unknown : tm.mkTerm(Kind::AND, {unknown, tm.mkTerm(Kind::NOT, {decided})});
}

// Exact X plane for a constant-position Sext. The kept window carries `a`'s own
// plane; the replicated copies above it are unknown exactly when the kept sign
// bit is, which is what fit_x_mask_to's signed branch already computes.
Term exact_sext_x_plane(cvc5::TermManager& tm, const hhds::Occurrence_node& node, Ntype_op op, const std::vector<Val>& a_in, int width) {
  if (op != Ntype_op::Sext || a_in.empty()) {
    return Term();
  }
  const Val& a = a_in.front();
  if (a.x_mask.isNull()) {
    return Term();
  }
  auto pos_pin = gu::get_driver_of_sink_name(node, "b");
  if (pos_pin.is_invalid() || !pos_pin.is_const()) {
    return Term();
  }
  Dlop posc = gu::const_of(pos_pin);
  if (posc.has_unknowns() || !posc.is_just_i64()) {
    return Term();
  }
  const int pos = static_cast<int>(posc.to_just_i64());
  if (pos < 1) {
    return Term();
  }
  Term axw = (pos > a.width) ? fit_x_mask_to(tm, a, pos) : a.x_mask;
  if (axw.isNull()) {
    return Term();
  }
  Term low = (pos == a.width) ? axw : bv_extract(tm, axw, pos - 1, 0);
  return fit_x_mask_to(tm, Val{low, pos, /*is_signed=*/true, low}, width);
}

// Require a binary mux and a literal, independent X for every stored bit.
// A propagated X mask by itself may be conservative for arithmetic. Use the
// fitted ITE operand so the witness respects the mux's original signedness.
Term memory_fill_witness(const hhds::Occurrence_pin& pin, const Val& value, const Term& din, int bits) {
  if (value.x_mask.isNull() || value.width != bits || value.term.getKind() != Kind::ITE || pin.is_const() || gu::is_graph_input_pin(pin)) {
    return din;
  }
  const auto mux = pin.get_master_node().base_node();
  if (gu::type_op_of(mux) != Ntype_op::Mux || gu::inp_sink_drivers(mux).size() != 3) {
    return din;
  }
  for (int arm : {1, 2}) {
    auto literal = gu::drv_at(mux, arm);
    // A signed destination wraps the fill in a Sext. A narrower window
    // would couple the high bits to the sign bit, forbidding this choice.
    if (!literal.is_invalid() && !literal.is_const() && !gu::is_graph_input_pin(literal)) {
      const auto cast = literal.get_master_node();
      if (gu::type_op_of(cast) != Ntype_op::Sext || gu::bits_of(literal) < bits) {
        continue;
      }
      const auto pos = gu::drv_at(cast, 1);
      if (pos.is_invalid() || !pos.is_const()) {
        continue;
      }
      const auto& count = gu::const_of(pos);
      if (count.has_unknowns() || !count.is_just_i64() || count.to_just_i64() < bits) {
        continue;
      }
      literal = gu::drv_at(cast, 0);
    }
    if (literal.is_invalid() || !literal.is_const()) {
      continue;
    }
    const auto& c = gu::const_of(literal);
    if (!c.is_numeric() || !c.has_unknowns()) {
      continue;
    }
    const auto pattern = c.to_binary();
    if (pattern.size() >= static_cast<size_t>(bits) && pattern.find_first_not_of('?', pattern.size() - bits) == std::string::npos) {
      // mux_arm_cond(0) selects pid 1, so ITE operands 1 and 2 match the pids.
      return value.term[3 - arm];
    }
  }
  return din;
}

}  // namespace

std::string Encoder::frame_tag(std::string_view prefix) {
  // "r3_" / "i3_" -> "3_" (same frame, opposite sides); "" -> "" (inductive).
  if (!prefix.empty() && (prefix.front() == 'r' || prefix.front() == 'i')) {
    prefix.remove_prefix(1);
  }
  return std::string(prefix);
}

std::string Encoder::flop_key(std::string_view hier) const {
  std::string c = canon_flop_name(hier);
  if (name_alias_ != nullptr) {
    if (auto it = name_alias_->find(c); it != name_alias_->end()) {
      return it->second;
    }
  }
  return c;
}

// Concrete reset/initial value of a flop's `initial` pin (the reset value), as a
// `width`-bit BV. Returns nullopt for a reset-less flop (no constant initial) —
// its power-on value is arbitrary, so the BMC caller seeds a fresh shared symbol
// instead. Unknown bits in the initial are masked to 0 in the value plane.
// Under `x_as_undefined` (formal.lec.gold_x=ignore), ONLY those literal unknown
// bits are marked in the undef plane. The known bits remain reset constraints:
// treating one partially-unknown word as wholly unconstrained can mask a real
// mismatch on its known lanes (notably a packed source flop against synthesized
// bit flops).
template <typename Node>
std::optional<Val> flop_initial_impl(cvc5::TermManager& tm, const Node& node, int width, bool x_as_undefined) {
  auto init_d = gu::get_driver_of_sink_name(node, "initial");
  if (init_d.is_invalid() || !init_d.is_const()) {
    return std::nullopt;
  }
  Dlop c = gu::const_of(init_d);
  if (c.is_just_i64()) {
    return Val{bv_const(tm, width, static_cast<uint64_t>(c.to_just_i64())), width, c.is_negative()};
  }
  auto bin = c.to_binary();
  std::string ubin;
  ubin.reserve(bin.size());
  bool any_unknown = false;
  for (auto& ch : bin) {
    if (ch != '0' && ch != '1') {
      ch = '0';
      any_unknown = true;
      ubin += '1';
    } else {
      ubin += '0';
    }
  }
  if (bin.empty()) {
    bin = "0";
    ubin = "0";
  }
  Val v{tm.mkBitVector(static_cast<uint32_t>(bin.size()), bin, 2), static_cast<int>(bin.size()), c.is_negative()};
  if (x_as_undefined && any_unknown) {
    v.x_mask = tm.mkBitVector(static_cast<uint32_t>(ubin.size()), ubin, 2);
  }
  Val out{fit_to(tm, v, width), width, c.is_negative()};
  out.x_mask = fit_x_mask_to(tm, v, width);
  return out;
}

std::optional<Val> flop_initial(cvc5::TermManager& tm, const hhds::Node_class& node, int width, bool x_as_undefined) {
  return flop_initial_impl(tm, node, width, x_as_undefined);
}

std::optional<Val> flop_initial(cvc5::TermManager& tm, const hhds::Occurrence_node& node, int width, bool x_as_undefined) {
  return flop_initial_impl(tm, node, width, x_as_undefined);
}

// Pipeline depth of a flop: the comptime `pipe_min` pin makes one Flop cell
// model a depth-d shift register (cgen expands it to d chained flops, see
// inou/cgen/cgen_verilog.cpp). Unset/<=1 => the plain single flop. The encoder
// must honor it or it UNDER-counts the latency — reading a `stage[3]`/`@[3]`
// pipeline flop as a single 1-cycle delay, which false-REFUTEs the v->prp miter
// (the emitted side expands the stages into d real flops).
static int flop_depth(const hhds::Occurrence_node& node) {
  auto pm = gu::get_driver_of_sink_name(node, "pipe_min");
  if (pm.is_const()) {
    auto d = gu::const_of(pm).to_just_i64();
    if (d > 1) {
      return static_cast<int>(d);
    }
  }
  return 1;
}

// Index width to address `size` entries: clog2(size), at least 1.
static int mem_addr_width(int size) {
  int w = 1;
  while ((1 << w) < size) {
    ++w;
  }
  return w;
}

// Decode the reader-invariant signature (size/bits/port-roles) of a Memory cell
// from its config pins. Mirrors inou/cgen's port decode (pid -> port*12+field).
Mem_sig read_mem_sig(const hhds::Node_class& node) {
  Mem_sig sig;
  // Pin walk, not an edge walk. `node` is always LOCAL -- query.cpp hands it a
  // body node, and the Occurrence_node overload in encode.hpp forwards
  // base_node(), which the hierarchy view takes straight from
  // graph->body().nodes() (hhds/graph.cpp:344), i.e. Flat context. So
  // inp_sorted_pins() sees exactly what inp_edges() saw here -- node-as-pin
  // (port 0) first, then ascending port order -- without decoding the memory's
  // dout fanout only to discard it. get_driver_pins() is the PLURAL reader on
  // purpose: the singular one returns drivers.front() with an assert that
  // compiles out under NDEBUG, so a sink that ever carried two drivers would
  // silently lose one and the rdport tally below would under-count. One driver
  // is one of the old edges, which keeps n_rd/n_wr the per-edge counts they were.
  for (const auto& sink : node.inp_sorted_pins()) {
    auto raw_pid = static_cast<int>(sink.get_port_id());
    auto pin_name = Ntype::get_sink_name(Ntype_op::Memory, raw_pid);
    for (const auto& driver : sink.get_driver_pins()) {
      if (pin_name == "bits") {
        if (driver.is_const()) {
          sig.bits = static_cast<int>(gu::const_of(driver).to_just_i64());
        }
      } else if (pin_name == "size") {
        if (driver.is_const()) {
          sig.size = static_cast<int>(gu::const_of(driver).to_just_i64());
        }
      } else if (std::string_view(pin_name).find("rdport") != std::string_view::npos) {
        if (driver.is_const()) {
          if (gu::const_of(driver).is_known_false()) {
            ++sig.n_wr;
          } else {
            ++sig.n_rd;
          }
        }
      }
    }
  }
  sig.addr_w = mem_addr_width(sig.size > 0 ? sig.size : 2);
  return sig;
}

// Stable cross-front-end correspondence key for a Memory cut. The signature is
// reader-invariant (same RTL array -> same size/bits/ports); the correspondence
// NAME, or for the memories a name cannot pair `occ` (running count of prior
// same-shape memories in walk order), disambiguates multiple identical
// memories, so corresponding memories collapse to one shared array symbol. See
// M4 in lec.md and query.cpp's memory-correspondence builder.
// NOTE: the key is the size×bits SHAPE + name/occurrence ONLY — deliberately NOT the
// read/write PORT COUNTS. The shared symbol is the memory's INITIAL CONTENTS, which
// depend only on the array shape, not on how many ports access it. firtool unrolls a
// dynamic write `regs[wr]<=d` into ~N const-address write ports, so the same RTL array
// can present a very different port count across front-ends (e.g. r4w65 vs r4w2); keying
// the init cut on port counts wrongly prevented those corresponding memories from sharing
// one initial array (a false-refute on any uninitialized-read). Matching by shape+name is
// the same premise already used for flop-state correspondence; the per-design read/write
// topology is still honored when building each side's next-state relation.
std::string mem_state_key(const Mem_sig& sig, int occ) { return std::format("\x01m:{}x{}#{}", sig.size, sig.bits, occ); }
std::string mem_state_key(const Mem_sig& sig, std::string_view name) { return std::format("\x01m:{}x{}:n:{}", sig.size, sig.bits, name); }

// Memory knowledge state (see encode.hpp).
namespace {
cvc5::Term mem_x_index(cvc5::TermManager& tm, const cvc5::Term& epoch, const cvc5::Term& addr) { return tm.mkTerm(Kind::BITVECTOR_CONCAT, {epoch, addr}); }
}  // namespace

Mem_x_state mem_x_fresh(cvc5::TermManager& tm, const Mem_sig& sig, bool unknown, const std::string& name) {
  const auto zero_w = bv_const(tm, sig.bits, 0);
  if (sig.size <= kMem_x_word_entries) {
    Mem_x_state s;
    s.words.assign(static_cast<size_t>(sig.size), unknown ? tm.mkTerm(Kind::BITVECTOR_NOT, {zero_w}) : zero_w);
    return s;
  }
  const auto ew = tm.mkBitVectorSort(kMem_x_epoch_bits);
  const auto sort
      = tm.mkArraySort(tm.mkBitVectorSort(kMem_x_epoch_bits + static_cast<uint32_t>(sig.addr_w)), tm.mkBitVectorSort(static_cast<uint32_t>(sig.bits)));
  const auto zero = bv_const(tm, sig.bits, 0);
  return Mem_x_state{.plane = tm.mkConstArray(sort, zero), .epoch = tm.mkConst(ew, name), .fill = unknown ? tm.mkTerm(Kind::BITVECTOR_NOT, {zero}) : zero};
}

cvc5::Term mem_x_read(cvc5::TermManager& tm, const Mem_x_state& s, const cvc5::Term& addr) {
  if (!s.words.empty()) {
    // An address past the last entry reads entry 0: every consumer marks such
    // a read wholly unknown itself (no stored word backs it).
    Term out = s.words.front();
    for (size_t i = 1; i < s.words.size(); ++i) {
      const auto at = bv_const(tm, static_cast<int>(addr.getSort().getBitVectorSize()), static_cast<uint64_t>(i));
      out = tm.mkTerm(Kind::ITE, {tm.mkTerm(Kind::EQUAL, {addr, at}), s.words[i], out});
    }
    return out;
  }
  return tm.mkTerm(Kind::BITVECTOR_XOR, {tm.mkTerm(Kind::SELECT, {s.plane, mem_x_index(tm, s.epoch, addr)}), s.fill});
}

Mem_x_state mem_x_write(cvc5::TermManager& tm, const Mem_x_state& s, const cvc5::Term& addr, const cvc5::Term& x) {
  if (!s.words.empty()) {
    Mem_x_state out = s;
    for (size_t i = 0; i < out.words.size(); ++i) {
      const auto at = bv_const(tm, static_cast<int>(addr.getSort().getBitVectorSize()), static_cast<uint64_t>(i));
      out.words[i] = tm.mkTerm(Kind::ITE, {tm.mkTerm(Kind::EQUAL, {addr, at}), x, out.words[i]});
    }
    return out;
  }
  return Mem_x_state{.plane = tm.mkTerm(Kind::STORE, {s.plane, mem_x_index(tm, s.epoch, addr), tm.mkTerm(Kind::BITVECTOR_XOR, {x, s.fill})}),
                     .epoch = s.epoch,
                     .fill = s.fill};
}

Mem_x_state mem_x_restart(cvc5::TermManager& tm, const Mem_x_state& s, const Mem_sig& sig, const cvc5::Term& cond, const cvc5::Term& fill,
                          const cvc5::Term& entries) {
  if (!s.words.empty()) {
    Mem_x_state out = s;
    for (size_t i = 0; i < out.words.size(); ++i) {
      const auto ix = static_cast<int>(i);
      const auto x = entries.isNull() ? fill : bv_extract(tm, entries, (ix + 1) * sig.bits - 1, ix * sig.bits);
      out.words[i] = tm.mkTerm(Kind::ITE, {cond, x, out.words[i]});
    }
    return out;
  }
  const auto one = bv_const(tm, static_cast<int>(kMem_x_epoch_bits), 1);
  const auto next = tm.mkTerm(Kind::BITVECTOR_ADD, {s.epoch, one});
  Mem_x_state out{.plane = s.plane, .epoch = tm.mkTerm(Kind::ITE, {cond, next, s.epoch}), .fill = tm.mkTerm(Kind::ITE, {cond, fill, s.fill})};
  if (entries.isNull()) {
    return out;
  }
  // Per-entry contents land in the new epoch only when `cond` holds; otherwise
  // the store goes to an epoch that is already over (s.epoch - 1), which no
  // read can address again -- a conditional write with no array-sorted ITE.
  const auto dead = tm.mkTerm(Kind::BITVECTOR_SUB, {s.epoch, one});
  for (int i = 0; i < sig.size; ++i) {
    const auto at = bv_const(tm, sig.addr_w, static_cast<uint64_t>(i));
    const auto index = tm.mkTerm(Kind::ITE, {cond, mem_x_index(tm, next, at), mem_x_index(tm, dead, at)});
    const auto x = bv_extract(tm, entries, (i + 1) * sig.bits - 1, i * sig.bits);
    out.plane = tm.mkTerm(Kind::STORE, {out.plane, index, tm.mkTerm(Kind::BITVECTOR_XOR, {x, out.fill})});
  }
  return out;
}

// Structural text shared with the query-side box-correspondence builder (see encode.hpp).
std::string box_node_key(const hhds::Node_class& n) {
  auto hp = n.get_hier_pos();
  if (hp == hhds::INVALID) {
    hp = hhds::ROOT;
  }
  return std::to_string(static_cast<uint64_t>(n.get_current_gid())) + ":" + std::to_string(static_cast<int64_t>(hp)) + ":"
         + std::to_string(static_cast<uint64_t>(n.get_debug_nid()));
}

static std::string occurrence_key_text(const hhds::Occurrence_index& index) {
  std::string key = std::to_string(static_cast<uint64_t>(index.path.root_gid()));
  for (const auto& step : index.path.steps()) {
    key += "/" + std::to_string(static_cast<uint64_t>(step.subnode.gid)) + ":" + std::to_string(static_cast<uint64_t>(step.subnode.value)) + ":";
    key += step.ordinal ? std::to_string(*step.ordinal) : "-";
  }
  key += "#" + std::to_string(static_cast<uint64_t>(index.object.gid)) + ":" + std::to_string(static_cast<uint64_t>(index.object.value));
  return key;
}

std::string box_node_key(const hhds::Occurrence_node& n) { return occurrence_key_text(n.get_occurrence_index()); }

// Backward walk from a property's cond driver. Counts each occurrence node
// once and keeps going through state, so the result is the whole COI. Also
// collects the graph inputs it reaches, via `in_pins` (pin key -> port name).
static Encoded::Cone_stats cone_of(const hhds::Occurrence_pin& start, std::vector<std::string>& reached_inputs) {
  Encoded::Cone_stats cs;
  absl::flat_hash_set<std::string> seen;
  absl::flat_hash_set<std::string> seen_in;
  std::vector<hhds::Occurrence_pin> work{start};
  while (!work.empty()) {
    auto pin = work.back();
    work.pop_back();
    if (pin.is_invalid()) {
      continue;
    }
    if (gu::is_graph_input_pin(pin)) {  // a bind, for a monitor graph
      std::string nm(pin.get_pin_name());
      if (seen_in.insert(nm).second) {
        reached_inputs.push_back(std::move(nm));
      }
      continue;
    }
    auto node = pin.get_master_node();
    if (node.is_invalid() || !seen.insert(box_node_key(node)).second) {
      continue;
    }
    ++cs.nodes;
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Memory) {
      ++cs.state;
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& drv : sink.get_driver_pins()) {
        work.push_back(drv);
      }
    }
  }
  return cs;
}

static bool is_state_op(Ntype_op op) { return op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Memory; }

// The modules with no body here (Sub occurrences a walk does not enter) and the
// state elements in the cone behind `start`, by box_node_key.
static std::vector<std::string> cone_boxes(const hhds::Occurrence_pin& start) {
  std::vector<std::string> out;
  absl::flat_hash_set<std::string> seen;
  std::vector<hhds::Occurrence_pin> work{start};
  while (!work.empty()) {
    auto pin = work.back();
    work.pop_back();
    if (pin.is_invalid() || gu::is_graph_input_pin(pin) || pin.is_const()) {
      continue;
    }
    auto node = pin.get_master_node();
    if (node.is_invalid() || !seen.insert(box_node_key(node)).second) {
      continue;
    }
    if (gu::type_op_of(node) == Ntype_op::Sub || is_state_op(gu::type_op_of(node))) {
      out.push_back(box_node_key(node));
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& drv : sink.get_driver_pins()) {
        work.push_back(drv);
      }
    }
  }
  return out;
}

// A native loop's domain index is a call binding: the body's index input has
// no driver, and its value is the iteration's (Encoder::encode, driver_val).
static std::optional<int64_t> loop_index_of(const hhds::Occurrence_pin& dpin) {
  const auto steps = dpin.path().steps();
  if (steps.empty() || !steps.back().ordinal) {
    return std::nullopt;
  }
  auto io = dpin.get_graph()->get_io();
  auto* lib = io ? io->get_library() : nullptr;
  auto parent = lib ? lib->get_graph(steps.back().subnode.gid) : std::shared_ptr<hhds::Graph>{};
  if (!parent) {
    return std::nullopt;
  }
  auto site = parent->get_node(hhds::Class_index{steps.back().subnode.value});
  if (auto loop = site.subnode_loop(); loop && loop->index_input && dpin.get_port_id() == *loop->index_input) {
    return loop->index_at(*steps.back().ordinal);
  }
  return std::nullopt;
}

uint64_t footprint_id(std::string_view text) {
  uint64_t h = 0xcbf29ce484222325ULL;  // 64-bit FNV-1a: a collision only joins two footprints
  for (const unsigned char c : text) {
    h ^= c;
    h *= 0x100000001b3ULL;
  }
  return h;
}

// The footprint of the cone behind `starts`: one backward walk through logic
// and state, as cone_of. The clock and reset of a register are the run's to
// drive when they are graph inputs, so they do not join two cones; a reset that
// logic computes is followed like any data.
Encoded::Footprint cone_footprint_over(const std::vector<hhds::Occurrence_pin>& starts) {
  Encoded::Footprint fp;
  absl::flat_hash_set<std::string> seen;
  absl::flat_hash_set<uint64_t> ids;
  std::set<std::string> resets;
  std::set<std::string> inputs;
  std::vector<hhds::Occurrence_pin> work(starts.begin(), starts.end());
  while (!work.empty()) {
    auto pin = work.back();
    work.pop_back();
    if (pin.is_invalid()) {
      continue;
    }
    if (pin.is_const()) {
      if (gu::const_of(pin).has_unknowns()) {
        ids.insert(footprint_id("x"));  // an unknown constant: one shared free value, conservatively
      }
      continue;
    }
    if (gu::is_graph_input_pin(pin)) {
      if (loop_index_of(pin)) {
        continue;  // a loop iteration's index: a constant of that iteration
      }
      std::string nm(pin.get_pin_name());
      ids.insert(footprint_id("in:" + nm));
      inputs.insert(std::move(nm));
      continue;
    }
    auto node = pin.get_master_node();
    if (node.is_invalid()) {
      continue;
    }
    auto key = box_node_key(node);
    if (!seen.insert(key).second) {
      continue;
    }
    ids.insert(footprint_id(key));
    const auto op = gu::type_op_of(node);
    const int clock_pid = is_state_op(op) ? static_cast<int>(Ntype::get_sink_pid(op, "clock_pin")) : -1;
    const int reset_pid = op == Ntype_op::Flop ? static_cast<int>(Ntype::get_sink_pid(op, "reset_pin")) : -1;
    const int init_pid = op == Ntype_op::Flop ? static_cast<int>(Ntype::get_sink_pid(op, "initial")) : -1;
    hhds::Occurrence_pin rst;
    hhds::Occurrence_pin init;
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto pid = static_cast<int>(sink.get_port_id());
      for (const auto& drv : sink.get_driver_pins()) {
        if (op == Ntype_op::Flop && pid == reset_pid && rst.is_invalid()) {
          rst = drv;
        }
        if (op == Ntype_op::Flop && pid == init_pid && init.is_invalid()) {
          init = drv;
        }
        if ((pid == clock_pid || pid == reset_pid) && !drv.is_invalid() && !drv.is_const() && gu::is_graph_input_pin(drv)) {
          continue;  // driven by the run, not data
        }
        work.push_back(drv);
      }
    }
    if (op == Ntype_op::Latch || op == Ntype_op::Memory) {
      fp.unreset_state = true;
    } else if (op == Ntype_op::Flop) {
      const bool by_input = !rst.is_invalid() && !rst.is_const() && gu::is_graph_input_pin(rst);
      const bool known = init.is_invalid() || (init.is_const() && !gu::const_of(init).has_unknowns());
      if (by_input && known) {
        resets.emplace(rst.get_pin_name());
      } else {
        fp.unreset_state = true;
      }
    }
  }
  fp.nodes.assign(ids.begin(), ids.end());
  std::sort(fp.nodes.begin(), fp.nodes.end());
  fp.reset_inputs.assign(resets.begin(), resets.end());
  fp.inputs.assign(inputs.begin(), inputs.end());
  return fp;
}

// 128-bit FNV-1a, two lanes; stable across runs and builds.
static std::string digest128(std::string_view data) {
  uint64_t a = 0xcbf29ce484222325ULL, b = 0x84222325cbf29ce4ULL;
  for (unsigned char c : data) {
    a = (a ^ c) * 0x100000001b3ULL;
    b = (b ^ (c + 0x9e)) * 0x100000001b3ULL;
  }
  return std::format("{:016x}{:016x}", a, b);
}

// Structural digest of the cone behind `starts`: Weisfeiler-Lehman refinement
// over the occurrence graph. A node's label is its op plus, per input port,
// the labels of its drivers; graph inputs keep their port name and constants
// their value, and a module with no body its name and `box_context`. Other
// internal names never enter, so a rename keeps the digest, and any change to
// logic, constants, widths or wiring inside the cone moves it.
std::string cone_digest_over(const std::vector<hhds::Occurrence_pin>& starts, const absl::flat_hash_map<std::string, std::string>* box_context) {
  std::vector<hhds::Occurrence_node> nodes;
  absl::flat_hash_map<std::string, int> index;
  std::vector<hhds::Occurrence_pin> work(starts.begin(), starts.end());
  auto pin_token = [](const hhds::Occurrence_pin& pin) -> std::string {
    if (gu::is_graph_input_pin(pin)) {
      // A loop body's index input is that iteration's value: two iterations of
      // one body are two cones (they shared one digest, so a stored proof of
      // one iteration was taken for another).
      if (const auto li = loop_index_of(pin)) {
        return std::format("k:{}:{}", *li, gu::bits_of(pin));
      }
      return std::format("in:{}:{}", pin.get_pin_name(), gu::bits_of(pin));
    }
    if (pin.is_const()) {
      // The Pyrope spelling keeps the sign, which to_verilog() drops: -C and C would be one constant.
      return std::format("k:{}:{}", gu::const_of(pin).to_pyrope(), gu::bits_of(pin));
    }
    return {};
  };
  while (!work.empty()) {
    auto pin = work.back();
    work.pop_back();
    if (pin.is_invalid() || !pin_token(pin).empty()) {
      continue;
    }
    auto node = pin.get_master_node();
    if (node.is_invalid()) {
      continue;
    }
    if (!index.emplace(box_node_key(node), static_cast<int>(nodes.size())).second) {
      continue;
    }
    nodes.push_back(node);
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& drv : sink.get_driver_pins()) {
        work.push_back(drv);
      }
    }
  }
  // Per node, per input port: (port, [driver token or node index + driver port + width]).
  struct In {
    int port;
    std::vector<std::tuple<std::string, int, int, int>> drv;  // token, node idx (-1), drv port, bits
  };
  std::vector<std::vector<In>> ins(nodes.size());
  std::vector<std::string> lab(nodes.size());
  for (size_t i = 0; i < nodes.size(); ++i) {
    for (const auto& sink : nodes[i].inp_sorted_pins()) {
      In in{static_cast<int>(sink.get_port_id()), {}};
      for (const auto& drv : sink.get_driver_pins()) {
        std::string tok = pin_token(drv);
        int j = -1;
        if (tok.empty() && !drv.is_invalid() && !drv.get_master_node().is_invalid()) {
          j = index.at(box_node_key(drv.get_master_node()));
        }
        in.drv.emplace_back(std::move(tok), j, static_cast<int>(drv.get_port_id()), gu::bits_of(drv));
      }
      ins[i].push_back(std::move(in));
    }
    // A module with no body here (a closed unit's free outputs, a blackbox) is
    // known by its name and by the assumes that read it: the free outputs of
    // two units with the same ports, or of two instances of one unit with
    // other inputs, are values that different contracts bound, and nothing
    // else in the cone tells them apart. A state element is known by the
    // assumes that read it too: two alike registers with no reset value are
    // two free values, and which one an assume bounds decides a goal over both.
    std::string module;
    const auto node_op = gu::type_op_of(nodes[i]);
    if (node_op == Ntype_op::Sub) {
      if (const auto sio = nodes[i].get_subnode_io(); sio != nullptr) {
        module = std::format(":{}", sio->get_name());
      }
    }
    if (box_context != nullptr && (node_op == Ntype_op::Sub || is_state_op(node_op))) {
      if (const auto it = box_context->find(box_node_key(nodes[i])); it != box_context->end()) {
        module += "|" + it->second;
      }
    }
    lab[i] = digest128(std::format("op:{}{}", static_cast<int>(gu::type_op_of(nodes[i])), module));
  }
  const std::vector<std::string> base = lab;
  size_t prev = 0;
  for (int round = 0; round < 64; ++round) {
    std::vector<std::string> next(nodes.size());
    for (size_t i = 0; i < nodes.size(); ++i) {
      std::string s = base[i];
      for (const auto& in : ins[i]) {
        s += std::format("|p{}", in.port);
        for (const auto& [tok, j, dport, bits] : in.drv) {
          s += j < 0 ? std::format(",{}", tok) : std::format(",n{}.{}:{}", lab[static_cast<size_t>(j)], dport, bits);
        }
      }
      next[i] = digest128(s);
    }
    lab = std::move(next);
    absl::flat_hash_set<std::string> distinct(lab.begin(), lab.end());
    if (distinct.size() == prev) {
      break;
    }
    prev = distinct.size();
  }
  std::vector<std::string> roots;
  for (const auto& start : starts) {
    std::string root = pin_token(start);
    if (root.empty() && !start.is_invalid() && !start.get_master_node().is_invalid()) {
      root = std::format("{}.{}", lab[static_cast<size_t>(index.at(box_node_key(start.get_master_node())))], static_cast<int>(start.get_port_id()));
    }
    roots.push_back(std::move(root));
  }
  std::sort(roots.begin(), roots.end());
  std::vector<std::string> sorted = lab;
  std::sort(sorted.begin(), sorted.end());
  std::string all = "root:";
  for (const auto& r : roots) {
    all += r + ";";
  }
  for (const auto& l : sorted) {
    all += "," + l;
  }
  return digest128(all);
}

Encoded::Cone_stats cone_over(const std::vector<hhds::Occurrence_pin>& seeds) {
  Encoded::Cone_stats cs;
  absl::flat_hash_set<std::string> seen;
  std::vector<hhds::Occurrence_pin> work(seeds.begin(), seeds.end());
  while (!work.empty()) {
    auto pin = work.back();
    work.pop_back();
    if (pin.is_invalid() || gu::is_graph_input_pin(pin)) {  // inputs are not nodes, as in cone_of
      continue;
    }
    auto node = pin.get_master_node();
    if (node.is_invalid() || !seen.insert(box_node_key(node)).second) {
      continue;
    }
    ++cs.nodes;
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Flop || op == Ntype_op::Latch || op == Ntype_op::Memory) {
      ++cs.state;
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& drv : sink.get_driver_pins()) {
        work.push_back(drv);
      }
    }
  }
  return cs;
}

const hhds::OccurrenceNodeRange& Encoder::forward_nodes(hhds::Graph* g, const ankerl::unordered_dense::set<hhds::Gid>& opaque) {
  for (auto& v : fwd_cache_) {
    if (v.g == g && v.opaque->size() == opaque.size()
        && std::all_of(opaque.begin(), opaque.end(), [&](const hhds::Gid gid) { return v.opaque->contains(gid); })) {
      return v.range;
    }
  }
  // The view keeps a pointer to its opaque set: the cache owns the copy.
  Fwd_view v;
  v.g = g;
  v.opaque = std::make_unique<ankerl::unordered_dense::set<hhds::Gid>>(opaque);
  v.range = g->occurrences(v.opaque->empty() ? nullptr : v.opaque.get()).nodes(hhds::Node_order::forward);
  fwd_cache_.push_back(std::move(v));
  return fwd_cache_.back().range;
}

Encoded Encoder::encode(hhds::Graph* g, const Io_name_map<Val>* shared_inputs, std::string_view prefix, const Io_name_map<cvc5::Term>* shared_mems,
                        const Io_name_map<Val>* shared_reads) {
  Encoded out;
  // A forked solver may inherit a locked static-initialization guard.
  // Keep scratch containers local and parse the debug filter once per encode.
  const std::vector<Val> empty_operands;
  const std::set<uint64_t> dbg_nodes = [] {
    std::set<uint64_t> s;
    if (const char* e = livehd::debug::env<"LHD_LEC_DBG_NIDS">()) {
      std::string str(e), cur;
      for (char c : str) {
        if (c == ',') {
          if (!cur.empty()) {
            s.insert(std::stoull(cur));
          }
          cur.clear();
        } else {
          cur += c;
        }
      }
      if (!cur.empty()) {
        s.insert(std::stoull(cur));
      }
    }
    return s;
  }();
  auto gio = g->get_io();

  // A producer and its consumer can reach the same pin through different hierarchy views.
  // The occurrence index preserves instance paths and loop ordinals across those views.
  absl::flat_hash_map<hhds::Occurrence_index, Val> pin2val;
  Io_name_map<int> bbox_occ;  // LEGACY blackbox occurrence per def-name — only when no box_keys_ map is set
  // Two-phase blackbox bookkeeping (keyed by structural nodekey): the assigned
  // correspondence key once its OUTPUTS are emitted, and the seeded state symbol
  // for a state-aware box. Outputs emit on the first visit (they need only the
  // state / nothing); the input-dependent bbin / UF-tie + next-state are emitted
  // in a later pass.
  absl::flat_hash_map<std::string, std::string> bb_outkey;
  absl::flat_hash_map<std::string, Val> bb_state_sym;

  auto fail = [&](const std::string& msg) -> Encoded& {
    if (out.ok) {
      out.ok = false;
      out.error = msg;
    }
    return out;
  };
  // A structural REFUSAL: a cell or shape this encoder does not model. Distinct
  // from the budget-out `fail`s (see Encoded::unsupported) — a refusal decides
  // nothing and a bigger `formal.work_budget` cannot change that, so the CLI turns
  // it into a hard error instead of an exit-0 "inconclusive" warning:
  // a latch design used to report status:pass, making every gate vacuous.
  auto fail_unsupported = [&](const std::string& msg) -> Encoded& {
    const bool first = out.ok;
    fail(msg);
    if (first) {
      out.unsupported = true;
    }
    return out;
  };

  // A miter supplies its total deadline. For a standalone per-encode allowance,
  // a recursive call inherits its parent's deadline.
  auto exhausted = [&]() -> Encoded& {
    out.budget_exhausted = true;
    return fail("encode work_budget exhausted (formal.work_budget)");
  };
  if (budget_work_ > 0 && sub_depth_ == 0) {
    deadline_ = livehd::work_clock::now() + std::chrono::seconds(budget_work_);
  }
  auto over_budget = [&]() -> bool { return deadline_ != livehd::work_clock::time_point{} && livehd::work_clock::now() >= deadline_; };
  if (over_budget()) {
    return exhausted();
  }

  // A value nothing constrains, one per use (set_undef_const_free). The number
  // keeps the names of one encode apart; it restarts, so every encode of the
  // same design spells the same names.
  const bool undef_free = undef_read_free_ && undef_const_free_ && !x_dontcare_;
  // The reference such an implementation is held against keeps the planes that
  // are otherwise left out for their cost: an unknown write into a
  // combinational array, an unknown reset, and a constant '?' enable or latch
  // gate (both read as on elsewhere). Without them it would refute against its
  // own copy.
  const bool ref_undef_exact = undef_const_free_ && x_dontcare_;
  if (sub_depth_ == 0) {
    undef_free_count_ = 0;
  }
  auto fresh_undef = [&](int width) -> Term {
    out.free_undef.push_back(tm_.mkConst(bv(width), std::format("{}impl_x{}", prefix, undef_free_count_++)));
    return out.free_undef.back();
  };

  // bit-vector literal of `width` bits from a constant pin's Dlop.
  auto const_val = [&](const auto& dpin) -> Val {
    Dlop c = gu::const_of(dpin);
    int width = std::max(1, c.get_signed_bits());
    bool sgn = c.is_negative();
    Term t;
    if (c.is_just_i64()) {
      t = bv_const(tm_, width, static_cast<uint64_t>(c.to_just_i64()));
    } else {
      // Wide / partially-unknown constant: build from the MSB-first binary string
      // (get_signed_bits() chars, no prefix). Unknown (X / don't-care) bits are masked
      // to 0 — consistent across two designs reading the same source constant.
      // Under x_dontcare (formal.lec.gold_x=ignore, REF side) the '?' positions ALSO
      // source the undef bit-plane, so the miter can exclude ref-unknown bits
      // from the compare instead of comparing an arbitrary concretization.
      // Under undef_free (formal.lec.impl_x=free, IMPL side) each '?' bit
      // takes a fresh value, and gets no plane: a plane would let the
      // implementation mask its own bugs.
      auto bin = c.to_binary();
      std::string ubin;
      ubin.reserve(bin.size());
      bool any_unknown = false;
      for (auto& ch : bin) {
        if (ch != '0' && ch != '1') {
          ch = '0';
          any_unknown = true;
          ubin += '1';
        } else {
          ubin += '0';
        }
      }
      if (bin.empty()) {
        bin = "0";
        ubin = "0";
      }
      width = static_cast<int>(bin.size());
      t = tm_.mkBitVector(static_cast<uint32_t>(width), bin, 2);
      if ((x_dontcare_ || undef_free) && any_unknown) {
        Val v{t, width, sgn};
        v.x_mask = tm_.mkBitVector(static_cast<uint32_t>(width), ubin, 2);
        if (x_dontcare_) {
          return v;
        }
        // An unknown sign is spelled as one digit but stands for the whole
        // stored width: free each of those bits, not copies of one.
        const int full = std::max(width, c.get_signed_bits());
        v.x_mask = fit_x_mask_to(tm_, v, full);
        v.term = fit(v, full);
        return Val{free_x_bits(tm_, v, fresh_undef(full)), full, sgn};
      }
    }
    return Val{t, width, sgn};
  };

  // Resolve a driver pin to its Val (constant literal or a computed SSA value).
  // Under occurrences().nodes(hhds::Node_order::forward), get_driver_pins() on an
  // occurrence sink resolves it across instance boundaries
  // to the real LEAF driver: a constant, a top primary input (a pin on the root
  // INPUT_NODE — resolved by port name from the seeded, cross-design-shared
  // inputs), or an ordinary producer pin identified by its occurrence.
  std::optional<hhds::Occurrence_index> missing_driver_key;
  auto missing_driver_text = [&]() { return missing_driver_key ? occurrence_key_text(*missing_driver_key) : std::string{}; };
  auto driver_val = [&](const hhds::Occurrence_pin& dpin, bool& ok) -> Val {
    ok = true;
    if (dpin.is_const()) {
      return const_val(dpin);
    }
    if (gu::is_graph_input_pin(dpin)) {
      // A native loop's domain index is a call binding, not a stored graph
      // edge. HHDS leaves the callee input boundary pin as the value-bearing
      // occurrence handle; recover the exact ordinal value from its final
      // path step. All ordinary/invariant inputs resolve through the parent
      // edge and therefore do not reach this branch with a non-empty path.
      const auto steps = dpin.path().steps();
      if (!steps.empty() && steps.back().ordinal) {
        auto io = dpin.get_graph()->get_io();
        auto* lib = io ? io->get_library() : nullptr;
        auto parent = lib ? lib->get_graph(steps.back().subnode.gid) : std::shared_ptr<hhds::Graph>{};
        if (parent) {
          auto site = parent->get_node(hhds::Class_index{steps.back().subnode.value});
          if (auto loop = site.subnode_loop(); loop && loop->index_input && dpin.get_port_id() == *loop->index_input) {
            const int64_t value = loop->index_at(*steps.back().ordinal);
            const int width = std::max(1, gu::real_width(dpin));
            return Val{bv_const(tm_, width, static_cast<uint64_t>(value)), width, value < 0};
          }
        }
      }
      auto it = out.inputs.find(dpin.get_pin_name());
      if (it != out.inputs.end()) {
        return it->second;
      }
      ok = false;
      return {};
    }
    const auto key = dpin.get_occurrence_index();
    auto it = pin2val.find(key);
    if (it == pin2val.end()) {
      missing_driver_key = key;
      ok = false;
      return {};
    }
    return it->second;
  };

  // 1-bit BV from a Bool predicate.
  auto pred_to_bv = [&](const Term& b) -> Term { return tm_.mkTerm(Kind::ITE, {b, bv_const(tm_, 1, 1), bv_const(tm_, 1, 0)}); };

  // A Clock_cell deliberately has no ordinary DATA value at P==1: one encoder
  // step is an edge, not a sampled clock level, and making its output globally
  // readable would silently accept clock-monitor logic we cannot model.  There
  // is one narrower place where its Boolean waveform is required, however: a
  // PROVEN child collapsed as a sequence transducer still has a structural
  // CLOCK input, and the parent's proof must establish that the two child
  // instances receive the same clock sequence.  Treating that port like an
  // ordinary box input currently stalls forever because driver_val() correctly
  // finds no value for the cell (XiangShan ExuBlock -> CSR was the measured
  // refusal).
  //
  // Build the waveform only for that boundary obligation.  It is the actual
  // gate function -- ordinary `clk & held_en`, active-low `clk | !held_en` --
  // so a gated-vs-ungated child clock still REFUTES.  The value is returned
  // locally and is never installed in pin2val: any non-clock Sub port, or any
  // ordinary data consumer of the same net, keeps the fail-closed behavior.
  std::function<Val(const hhds::Occurrence_pin&, bool&, int)> clock_box_input;
  livehd::latch_contract::Clock_port_cache clock_port_cache;
  clock_box_input = [&](const hhds::Occurrence_pin& pin, bool& ok, int depth) -> Val {
    ok = false;
    if (pin.is_invalid() || depth > 16) {
      return {};
    }
    const auto cc = clock_cell_on(pin);
    if (cc.cell.is_invalid()) {
      return driver_val(pin, ok);
    }
    if (cc.div != 1 || cc.clk_ref.is_invalid()) {
      return {};
    }

    bool rok = true;
    Val rv = clock_box_input(cc.clk_ref, rok, depth + 1);
    if (!rok || rv.term.isNull()) {
      return {};
    }
    Term ref_hot = tm_.mkTerm(Kind::DISTINCT, {rv.term, bv_const(tm_, rv.width, 0)});

    Term en_hot = tm_.mkBoolean(true);
    for (const auto& guard : {cc.en, cc.optional}) {
      if (guard.is_invalid()) {
        continue;
      }
      bool eok = true;
      Val ev = driver_val(guard, eok);
      if (!eok || ev.term.isNull()) {
        return {};  // enable cone is not encoded yet; the fixpoint retries
      }
      const auto hot = tm_.mkTerm(Kind::DISTINCT, {ev.term, bv_const(tm_, ev.width, 0)});
      en_hot = tm_.mkTerm(Kind::AND, {en_hot, hot});
    }
    Term wave = cc.invert ? tm_.mkTerm(Kind::OR, {ref_hot, tm_.mkTerm(Kind::NOT, {en_hot})}) : tm_.mkTerm(Kind::AND, {ref_hot, en_hot});
    ok = true;
    return Val{pred_to_bv(wave), 1, false};
  };

  // ---- Inputs: shared symbol or a fresh one, mapped onto the input driver pin.
  for (const auto& d : gio->get_input_pin_decls()) {
    auto dpin = g->get_input_pin(d.name);
    int w = gu::real_width(dpin, *gio, d.name);
    if (w == 0) {
      // A width-less input is a scalar control signal — a clock (abstracted out
      // of the relational encoding via the flop-state cut) or a 1-bit reset /
      // enable. Both designs read the same RTL, so a missing bits attr is
      // consistent across sides; default to 1 rather than refusing to encode.
      // (A genuinely multi-bit input always carries a bits attr from tolg.)
      w = 1;
    }
    bool sgn = dpin.is_invalid() ? !gio->is_unsign(d.name) : !gu::is_unsign(dpin);
    Val v;
    if (shared_inputs != nullptr) {
      auto it = shared_inputs->find(d.name);
      if (it != shared_inputs->end()) {
        v = it->second;
        // The shared symbol's VALUE (bits) is shared across designs, but its SIGN
        // is THIS design's interpretation — the two front-ends can disagree on a
        // port's signedness (e.g. yosys-slang stamps a 32-bit reg `signed`, native
        // slang `unsigned`), and each must extend the bus by ITS OWN sign downstream
        // (a u64() cast of an unsigned source zero-extends; of a signed source
        // sign-extends). Adopt the local sign so the same value isn't sign-extended
        // on one side and zero-extended on the other.
        v.is_signed = sgn;
        // Reconcile a width disagreement by EXTENDING up to the wider view, never
        // truncating: the readers can undercount a bus width by a sign-bit slot
        // (the "bit-width trap"); truncating to the narrower side would drop the top
        // bit (e.g. d=0x80 -> 0). The shared symbol is built at the max width in
        // query.cpp, so this only ever extends (defensively).
        if (v.width < w) {
          v.term = fit(v, w);
          v.width = w;
        }
      }
    }
    if (v.term.isNull()) {
      v = Val{tm_.mkConst(bv(w), std::string(prefix) + d.name), w, sgn};
    }
    out.inputs[d.name] = v;  // resolved by name in driver_val (graph-input pins)
  }

  // ---- Release pairs (graph/release_pair.hpp) of the design's own ports: where the mask bit is 0 the port releases, and
  // the reference does not know the value bit. An implementation's bits stay what they are.
  const bool release_dontcare = x_dontcare_ && release_unknown_ && sub_depth_ == 0;
  auto port_of = [](const auto& decls) {
    absl::flat_hash_map<uint32_t, std::string_view> names;
    for (const auto& d : decls) {
      names.emplace(static_cast<uint32_t>(d.port_id), d.name);
    }
    return names;
  };
  auto released_bits = [&](const Val& drive, int width) -> Term {
    const Term on = fit(drive, width);
    if (never_unknown(drive.x_mask) && on.isBitVectorValue() && !on.getBitVectorValue(2).contains('0')) {
      return {};  // it always drives
    }
    const Term off = tm_.mkTerm(Kind::BITVECTOR_NOT, {on});
    return never_unknown(drive.x_mask) ? off : tm_.mkTerm(Kind::BITVECTOR_OR, {off, fit_x_mask_to(tm_, drive, width)});
  };
  auto add_x = [&](Val& v, const Term& x) {
    if (!x.isNull()) {
      v.x_mask = v.x_mask.isNull() ? x : tm_.mkTerm(Kind::BITVECTOR_OR, {v.x_mask, x});
    }
  };
  if (release_dontcare) {
    absl::flat_hash_map<uint32_t, std::string_view> names;
    for (const auto& d : gio->get_input_pin_decls()) {
      const auto pin = g->get_input_pin(d.name);
      if (pin.is_invalid() || !pin.attr(livehd::attrs::drive_port).has()) {
        continue;
      }
      if (names.empty()) {
        names = port_of(gio->get_input_pin_decls());
      }
      if (const auto it = names.find(pin.attr(livehd::attrs::drive_port).get()); it != names.end()) {
        Val& v = out.inputs.at(d.name);
        add_x(v, released_bits(out.inputs.at(std::string(it->second)), v.width));
      }
    }
  }

  // ---- M2 flop cut-points (register-correspondence SEC). Each Flop's Q (driver
  // pin 0) is a CURRENT-STATE symbol, shared across the two designs by its
  // preserved name (so a 1:1 latch map falls out of name equality). Seeded here,
  // before the combinational loop, so downstream comb reads resolve it like an
  // input; the matching NEXT-STATE value is emitted as a synthetic output after
  // the loop, and the miter then compares next-states alongside primary outputs.
  // occurrences().nodes(hhds::Node_order::forward) descends the whole instance tree, so flops at EVERY level
  // (e.g. a register inside a StageReg pipeline-register instance) are cut here.
  // The cross-design correspondence key is the Verilog-style hierarchical name
  // (get_hier_name = instance path + register name), matching query.cpp's shared
  // current-state symbols. (`flops` keeps the hier Node_class for the post-loop
  // next-state emission.)
  // Subnode Gids the hierarchical walks treat as OPAQUE: any Sub whose def name
  // is in the proven-module collapse set. forward_hier(&opaque) then yields them
  // as leaf Subs (not descended), so the blackbox path collapses them instead of
  // flattening — and their internal state is NOT cut here (the box models it).
  // Found via a HIERARCHICAL scan (a collapse def instantiated only NESTED
  // below a flattened parent would be missed by a top-level scan, and the walk
  // would then descend it while the Sub handler still boxes it — cutting its
  // internal flops on one side only); gids are name-hash stable, so one
  // instance pins the gid for every instance of the same def.
  // fast_hier (not forward_hier): a set build needs no topological order, and
  // this runs once per encode() -- i.e. once per BMC cycle -- so materializing
  // the whole flattened design here costs 56 B/node EVERY cycle. fast_hier is
  // O(depth). It also cannot honor an opaque scope, which is exactly right here:
  // this walk DISCOVERS the opaque set and must see every Sub (the scope is
  // installed below, once `opaque` is known).
  ankerl::unordered_dense::set<hhds::Gid> opaque_subs;
  if (collapse_defs_ != nullptr) {
    for (auto sn : g->grouped_hierarchy().nodes()) {
      if (gu::type_op_of(sn) != Ntype_op::Sub) {
        continue;
      }
      auto sio = sn.get_subnode_io();
      if (sio != nullptr && collapse_defs_->count(std::string(sio->get_name())) > 0) {
        opaque_subs.insert(sn.get_subnode_gid());
      }
    }
  }
  const ankerl::unordered_dense::set<hhds::Gid>* opaque = opaque_subs.empty() ? nullptr : &opaque_subs;
  // The forward occurrence order, built once per (graph, opaque scope) for the
  // Encoder's lifetime: a BMC unrolling encodes each design once per cycle and
  // walks this order seven times per encode, and building it (a topological
  // sort resolving every sink's drivers across the hierarchy) was a fifth of
  // a sampled dino run.
  const hhds::OccurrenceNodeRange& fwd_nodes = forward_nodes(g, opaque_subs);
  std::vector<hhds::Occurrence_node> flops;
  absl::flat_hash_set<std::string> flop_names;
  std::vector<int> flop_depths;                  // pipe_min depth per flop (>=1)
  std::vector<std::vector<Val>> flop_internals;  // depth>1: the d-1 INTERNAL stage
                                                 // current-states, din-side -> Q-side
  // Internal pipeline-stage current-state for a depth-d flop with output key K:
  // K (the Q stage, seeded below like any flop) plus d-1 hidden stages keyed
  // "K\x02p<i>". Shared/threaded by key exactly like Q (the BMC unroll re-seeds
  // them from each cycle's emitted next-state; the power-on cycle gets a fresh
  // arbitrary value, sound for a reset-less pipeline register).
  auto seed_state = [&](const std::string& key, int w, bool sgn) -> Val {
    Val v;
    if (shared_inputs != nullptr) {
      if (auto it = shared_inputs->find(key); it != shared_inputs->end()) {
        v = it->second;
        // query.cpp pre-builds this shared symbol at the MIN width seen across
        // ref+impl (the value's width): a wider local flop (cgen's spare-sign-
        // bit reg) EXTENDS it here, so the headroom bits are pinned to the
        // value's extension instead of ranging free — a free headroom bit has
        // no counterpart on the narrow side and spuriously refutes any design
        // whose control reads the flop unmasked (`vld != 0`) before the first
        // real write (see tests/equiv/flop_init_headroom). Fit BEFORE adopting
        // the local sign: the extension must follow the SHARED symbol's own
        // (narrow, value-semantics) signedness, not this side's container
        // signedness. Always fit to the LOCAL w so every term feeding this
        // design's next-state ITE (din/self/source) agrees on width — a stale
        // "only ever extends" check left v wider than w on that side,
        // producing a width-mismatched ITE that crashes the cvc5 encode (the
        // worker then dies and the auto-portfolio swallows it as INCONCLUSIVE).
        if (v.width != w) {
          v.x_mask = fit_x_mask_to(tm_, v, w);  // BEFORE the value: needs v's old width
          v.term = fit(v, w);
          v.width = w;
        }
        v.is_signed = sgn;
      }
    }
    if (v.term.isNull()) {
      v = Val{tm_.mkConst(bv(w), std::string(prefix) + key), w, sgn};
    }
    return v;
  };
  // A LATCH is a state endpoint exactly like a flop once a phase schedule
  // exists: the schedule says WHICH microstep it closes in, and tolg already
  // baked `din = gate ? d : q`, so the transition is an ordinary
  // flop-with-enable. Without a schedule it stays REFUSED below (there is no
  // sub-period resolution to close it in, and encoding it as committing every
  // step is the false-PROVEN class this whole task exists to remove).
  const bool phased = phase_plan_ != nullptr;
  // An ALWAYS-TRANSPARENT latch is not state: its window never closes, so it is
  // a wire. Encoding it as a flop-with-enable would add a full period of delay
  // the hardware does not have (cgen already emits it as `always_comb` with a
  // blocking assign, so the emitted Verilog and the encoding would disagree).
  auto is_transparent_latch = [&](const hhds::Occurrence_node& n) {
    if (!phased || gu::type_op_of(n) != Ntype_op::Latch) {
      return false;
    }
    auto it = phase_plan_->ep.find(box_node_key(n));
    return it != phase_plan_->ep.end() && it->second.transparent;
  };
  // Combinational AND of a guard's canonicalized enable cones, for the P == 1
  // path (no sub-period resolution: one step IS the reference edge).
  auto guard_term = [&](const std::string& gkey, bool& gok) -> Commit_level {
    Commit_level acc;
    auto it = phase_plan_->guard_cones.find(gkey);
    if (it == phase_plan_->guard_cones.end()) {
      gok = false;
      return acc;
    }
    for (const auto& cone : it->second) {
      bool ok2 = true;
      Val gv = driver_val(cone, ok2);
      if (!ok2 || gv.term.isNull()) {
        gok = false;
        return {};
      }
      acc.require(tm_, gate_level(tm_, gv));
    }
    if (acc.on.isNull()) {
      gok = false;
    }
    return acc;
  };
  // Hier-safe transparent arm: latch_contract's version resolves class-local
  // pins, which carry no hier position and so would miss pin2val for a latch
  // inside an instance.
  auto transparent_arm = [&](const hhds::Occurrence_node& n) -> hhds::Occurrence_pin {
    auto q = n.get_driver_pin(0);
    auto dd = livehd::latch_contract::sink_driver_hier(n, "din");
    if (dd.is_invalid() || dd.is_const() || gu::is_graph_input_pin(dd)) {
      return {};
    }
    auto mux = dd.get_master_node();
    if (gu::type_op_of(mux) != Ntype_op::Mux) {
      return {};  // raw yosys D/EN shape: `din` IS already the transparent value
    }
    bool has_q_arm = false;
    hhds::Occurrence_pin other;
    for (const auto& sink : mux.inp_sorted_pins()) {
      if (sink.get_port_id() == 0) {
        continue;  // the selector is the gate, not an arm
      }
      for (const auto& driver : sink.get_driver_pins()) {
        if (!driver.is_invalid() && driver.get_occurrence_index() == q.get_occurrence_index()) {
          has_q_arm = true;
        } else if (other.is_invalid()) {
          other = driver;
        }
      }
    }
    if (has_q_arm) {
      return other;
    }
    return {};
  };
  absl::flat_hash_map<hhds::Occurrence_index, Val> deferred_preview_state;
  auto forwards_preview = [&](const hhds::Occurrence_node& node) {
    if (!phased || single_step() || microstep_ != static_cast<int>(Phase::Fall)) {
      return false;
    }
    auto it = phase_plan_->ep.find(box_node_key(node));
    return it != phase_plan_->ep.end() && it->second.forward_off_at_fall;
  };
  for (auto node : fwd_nodes) {
    auto op = gu::type_op_of(node);
    if (op != Ntype_op::Flop && !(phased && op == Ntype_op::Latch)) {
      continue;
    }
    if (is_transparent_latch(node)) {
      continue;  // a wire, not a state cut -- see is_transparent_latch
    }
    auto qpin = node.get_driver_pin(0);
    if (qpin.is_invalid()) {
      continue;
    }
    int w = gu::real_width(qpin);
    if (w == 0) {
      w = 1;
    }
    bool sgn = !gu::is_unsign(qpin);
    std::string nm = flop_key(node.get_hier_name());
    // A logical name is not a physical identity. Transparent wrappers (or
    // explicit aliases) must never merge two distinct state occurrences.
    // Check the actual encoding view, respecting opaque/certified children;
    // scanning the fully expanded design would defeat compact-loop proofs.
    // A structural refusal: the same graph always collides, so no retry or
    // bigger budget can change it.
    if (!flop_names.insert(nm).second) {
      return fail_unsupported("ambiguous logical state name '" + nm + "': distinct state occurrences require distinct logical names");
    }
    out.cone_seed[nm] = qpin;
    Val v = seed_state(nm, w, sgn);
    bool was_shared = shared_inputs != nullptr && shared_inputs->find(nm) != shared_inputs->end();
    if (const char* dump_enc = livehd::debug::env<"LHD_LEC_DUMP_ENC">();
        dump_enc != nullptr && (dump_enc[0] == '\0' || nm.find(dump_enc) != std::string::npos)) {
      std::fprintf(stderr, "[LEC_ENC pfx=%s] flop hier='%s' key='%s' w=%d sgn=%d shared=%d xmask=%d term=%s\n", std::string(prefix).c_str(),
                   node.get_hier_name().c_str(), nm.c_str(), w, sgn ? 1 : 0, was_shared ? 1 : 0, v.x_mask.isNull() ? 0 : 1, v.term.toString().c_str());
    }
    // A qualified preview's falling-edge readers need the settled live D when
    // the ICG is off. Defer Q until D is encoded, so no downstream cone can
    // cache the stale state value during the combinational fixpoint.
    if (forwards_preview(node)) {
      deferred_preview_state[qpin.get_occurrence_index()] = v;
    } else {
      pin2val[qpin.get_occurrence_index()] = v;
    }
    out.inputs[nm] = v;
    flops.push_back(node);

    int depth = flop_depth(node);
    flop_depths.push_back(depth);
    std::vector<Val> internals;  // [s0 .. s(d-2)], din-side -> Q-side
    internals.reserve(depth > 1 ? static_cast<size_t>(depth - 1) : 0);
    for (int s = 0; s + 1 < depth; ++s) {
      internals.push_back(seed_state(nm + "\x02p" + std::to_string(s), w, sgn));
    }
    flop_internals.push_back(std::move(internals));
  }

  // ---- M4 memory cut, phase 1: decode each Memory and SEED its read douts with
  // fresh symbols (like a flop Q) so the combinational loop can consume them.
  // The actual dout = select(array, addr) and the write next-state are emitted in
  // phase 2 (after the loop), once addr/din/enable have been computed; an
  // equality ties the fresh dout to its real value. This mirrors the BMC
  // fresh-var deferral and is sound for both async and registered reads.
  auto ends_with = [](std::string_view s, std::string_view suf) { return s.size() >= suf.size() && s.compare(s.size() - suf.size(), suf.size(), suf) == 0; };
  // formal.ignore_memory: does the user's list name THIS memory? Matched three
  // ways because the two front-ends spell a memory differently and the user
  // types whatever the diagnostic printed: the full hier name, its canonical
  // form (canon_flop_name strips the per-design instance prefix, so one entry
  // covers both sides), or the bare leaf name after the last '.'.
  auto mem_ignored = [&](const hhds::Occurrence_node& n) { return ignore_memory_ != nullptr && memory_is_ignored(n, *ignore_memory_); };
  struct MPort {
    bool rd = false;
    hhds::Occurrence_pin addr, din, en;
  };
  struct MemCut {
    hhds::Occurrence_node node;
    std::string key;
    Mem_sig sig;
    std::vector<MPort> ports;
    int wensize = 0;
    // Per-(read,write) forwarding matrix (graph/cell.cpp): bit r*n_wr + w.
    // Held as the const itself — Dlop::bit_test is arbitrary precision, and
    // n_rd*n_wr overflows an int on wide (many-port) shapes.
    spool_ptr<Dlop> fwd;
    // Per-(read,write) UNDEFINED matrix (graph/cell.cpp pid 15), same layout as
    // `fwd`: ordering="none" says a colliding read has no defined value. On the
    // REFERENCE side that becomes an X bit-plane on the read dout, so the miter
    // excludes the collision window from the compare (the memory analogue of a
    // '?' constant under formal.lec.gold_x=ignore). The VALUE is untouched.
    spool_ptr<Dlop> undef;
    int mtype = -1;
    bool is_rom = false;
    cvc5::Term a_cur;
    Mem_x_state x_cur;     // BMC reference memory knowledge (null = all known)
    bool x_track = false;  // reference port memory: an unknown write builds x_cur
    // a_cur came from `shared_mems` (the SAME symbol on both designs) rather
    // than being minted per-design. The whole-array bulk-update record is only
    // meaningful then: `a_next = cond ? from_bus(bus) : a_cur` proves nothing
    // about the hold arm when each side holds a DIFFERENT free array.
    bool a_cur_shared = false;
    std::vector<Term> rd_fresh;  // dout symbol per read port (port order): a
                                 // fresh within-cycle var (async/comb, tied via
                                 // equalities) OR a seeded current-state symbol
                                 // (type==1 sync, threaded via next_read).
    std::vector<hhds::Occurrence_pin> rd_addr;
    std::vector<hhds::Occurrence_pin> rd_enable;
    std::vector<std::string> rd_key;  // "<key>:rd<N>" per read port (sync threading)
    std::vector<Term> rd_xmask;       // per read port: deferred X bit-plane symbol (null = fully known)
    std::vector<Term> rd_xcur;        // sync (type==1) only: the plane threaded IN from last cycle (null = none)
    // Whole-array support (the `update` bus is driven): one update/read_all bus
    // instead of N per-entry ports. `is_comb` (type==2, no clock) => no persistent
    // state (no next_mem); reads/read_all reflect the post-update array.
    hhds::Occurrence_pin update, update_enable, reset, init;
    bool is_whole = false;
    bool is_comb = false;
    hhds::Occurrence_pin ra_pin;  // async read_all driver pin (size*bits)
    cvc5::Term ra_fresh;          // deferred read_all symbol (tied in phase 2)
    cvc5::Term ra_xmask;          // ... and its undef plane (null = fully known)
    // enable of the Clock_cell gating each CLOCK SINK, keyed like
    // Memory_clocks::lanes (port block; 0 when `clocks.single`). Absent = a
    // plain clock; an invalid pin = an identity cell (commits every step).
    // PER SINK, not per memory: with per-port clocks, port 1 on a plain clk_b
    // used to inherit port 0's gate enable -- `if (we0 && en)` on the clk_b
    // port was PROVEN equal to `if (we0)`. Recorded as a PIN in phase 1 and
    // resolved to a term in phase 2 -- the combinational fixpoint has not run
    // yet when the clock scan happens.
    std::map<size_t, hhds::Occurrence_pin> commit_en;
    // Clock INPUT lanes (memory_clocks): consumed by phase 2 only when the
    // design is multi-clock, to commit on a detected edge of the memory's OWN
    // clock exactly like a flop on that clock.
    Memory_clocks clocks;
    std::vector<size_t> rd_pid;  // per read port (rd_fresh order): its cell port index
    // Per read port (rd_fresh order): the free value an UNDEFINED read returns
    // on the implementation side (set_undef_read_free); null = none.
    std::vector<Term> rd_xfree;
    // formal.ignore_memory: the user EXCLUDED this memory from the comparison.
    // It is blackboxed -- every read dout becomes ONE SHARED free symbol per
    // (memory, port, cycle) across ref and impl, and no next-state array is
    // built -- so the proof says nothing about what it stores. A disclosed
    // ASSUMPTION, exactly like formal.lec.trust on a def.
    bool ignored = false;
  };
  std::vector<MemCut> mem_cuts;
  Io_name_map<int> mem_occ;  // per-signature occurrence -> stable key
  for (auto node : fwd_nodes) {
    if (gu::type_op_of(node) != Ntype_op::Memory || !node.has_out_edges()) {
      continue;
    }
    MemCut mc;
    mc.node = node;
    mc.sig = read_mem_sig(node);
    if (mc.sig.bits <= 0 || mc.sig.size <= 0) {
      return fail("memory '" + gu::debug_name(node) + "' missing bits/size");
    }
    if (mem_keys_ != nullptr) {
      auto kit = mem_keys_->find(box_node_key(node));
      if (kit == mem_keys_->end()) {
        // The builder walks the same hierarchy with the same predicate, so a
        // miss means the walks drifted apart: an invented key could alias a
        // different memory, so fail loudly (INCONCLUSIVE) instead.
        return fail("memory '" + gu::debug_name(node) + "' missing from the memory-correspondence map (builder/encoder walk drift)");
      }
      mc.key = kit->second;
    } else {
      std::string sg = std::to_string(mc.sig.size) + "x" + std::to_string(mc.sig.bits);  // shape only; occ matches by walk order
      mc.key = mem_state_key(mc.sig, mem_occ[sg]++);
    }
    mc.ignored = mem_ignored(node);
    mc.clocks = memory_clocks(node);
    // ---- FAIL CLOSED on a memory clocked by anything but the reference clock.
    // In a SINGLE-clock design this encoder abstracts a Memory's clock_pin and
    // posclk: every write is modelled as landing once per step. (A MULTI-clock
    // design gates every memory commit on a detected edge of the memory's own
    // clock instead -- phase 2, `memory_clocks` -- and refuses a clock lane it
    // cannot resolve to an input.) The once-per-step model is right for a
    // memory on the single reference clock and silently WRONG otherwise -- measured, a
    // memory written on `negedge clk` came back PROVEN equal to the same memory
    // written on `posedge clk`, and a gated-clock write PROVEN equal to an
    // ungated one. (pass.single_edge does not cover this either: its trigger
    // scans Flop/Fflop/Latch, so a negedge MEMORY does not even fire it.)
    //
    // Match a clock sink by PID, never by name: with several clock sinks port
    // `p` is clocked by pid `p*Memory_port_stride + clock_pin`, and
    // Ntype::get_sink_name spells every pid >= Memory_port_stride as
    // "<pid><name>" ("18clock_pin" for port 1). A `pn == "clock_pin"` test
    // therefore saw ONLY port 0's lane: a gated or derived clock on port 1+
    // skipped the Clock_cell decode, the div/invert refusals and
    // memory_clock_shape_ok, and in a single-clock design was silently
    // modelled as committing every step (false PROVEN -- see
    // inou/prp/tests/equiv/lec/mem_clock_cell_port1.v).
    constexpr auto mem_stride = static_cast<int>(Ntype::Memory_port_stride);
    const auto mem_ck_pid = static_cast<int>(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin"));
    for (const auto& sink : node.inp_sorted_pins()) {
      const auto raw = static_cast<int>(sink.get_port_id());
      std::string pn = Ntype::get_sink_name(Ntype_op::Memory, raw);
      const bool is_clock = raw % mem_stride == mem_ck_pid;
      for (const auto& driver : sink.get_driver_pins()) {
        if (pn == "posclk") {
          if (driver.is_known_false()) {
            return fail_unsupported("memory '" + gu::debug_name(node)
                                    + "' is written on the FALLING clock edge, which this encoder does not model "
                                      "(it treats every memory write as landing once per step)");
          }
          // PER-PORT clock edges (Ntype::Memory_posclk_mixed): the source memory's
          // ports do not all commit on the same edge, so the reader could not
          // represent it and said so. A latch may mix phases -- that is what the
          // formal phase schedule is for -- a memory may not; the encoder has ONE
          // commit point per memory. This is a FORMAL refusal, not a read error:
          // the language allows the shape, so it parses
          // and regenerates, and the user opts back in per memory.
          const std::vector<std::string> no_ignored;
          if (auto error = mixed_memory_edge_error(node, ignore_memory_ ? *ignore_memory_ : no_ignored); !error.empty()) {
            return fail_unsupported(error);
          }
        } else if (is_clock) {
          // DERIVED-BY-LOGIC only. A tech-mapped netlist routes the clock through
          // a clock buffer, which is a `Sub` and resolves to
          // no input either -- but it is the same clock, and refusing it would
          // reject every mapped design. So: refuse when any lane of the clock is
          // ordinary combinational LOGIC in this graph (an And gate, an inverter,
          // a mux, a divider's Q), and allow an opaque instance. A tech-mapped
          // ICG cell is therefore still not caught here; that needs cell-model
          // awareness and is the pre-existing behaviour for mapped netlists.
          // memory_clock_shape_ok, not the bare Sub test: the abc read-back does
          // not wire the buffer cell to clock_pin directly -- it wraps it in a
          // Set_mask concat -- so the immediate driver is a Set_mask and the Sub
          // exemption alone refuses every mapped memory.
          // A recognized Clock_cell IS modellable, and this is the
          // half the M8 fold structurally cannot reach: that fold rewrites flop
          // clocks into enables and never touches a Memory's clock_pin. Gate the
          // writes on the cell's enable instead of refusing.
          //
          // The enable's VALUE cannot be built here: this scan is phase 1, before
          // the combinational fixpoint, so no Val exists for the cone yet. Record
          // the driver PIN and resolve it in phase 2, where every write folds.
          if (auto cc = clock_cell_on(driver); !cc.cell.is_invalid()) {
            if (cc.div != 1) {
              return fail_unsupported("memory '" + gu::debug_name(node) + "' is clocked by a Clock_cell with div=" + std::to_string(cc.div)
                                      + ", which is not implemented (v1 is div=1 only)");
            }
            if (cc.invert) {
              return fail_unsupported("memory '" + gu::debug_name(node)
                                      + "' is clocked by an INVERTED Clock_cell; this encoder models every memory "
                                        "write as landing once per step and cannot express the opposite edge");
            }
            if (resolve_clk_input(cc.clk_ref).is_invalid()) {
              return fail_unsupported("memory '" + gu::debug_name(node) + "' is clocked by a Clock_cell whose clk_ref is itself derived");
            }
            if (!cc.optional.is_invalid()) {
              return fail_unsupported("memory '" + gu::debug_name(node) + "' cannot use an optional clock gate");
            }
            // invalid => an identity cell: commits every step
            mc.commit_en[mc.clocks.single ? 0 : static_cast<size_t>(raw) / Ntype::Memory_port_stride] = cc.en;
            continue;
          }
          // A spelled-out ICG, `clk & en` (a mapped netlist's latch-based gate
          // reaches here as And(clock input, latch Q)): the same contract as a
          // Clock_cell -- the write commits on the reference edge iff `en`
          // holds this step -- and the same fold the flops get (the And-ICG
          // branch of the next-state encoding). Exactly one operand must be a
          // clock input and exactly one other non-constant operand the enable;
          // any other shape still falls through to the refusal below.
          if (auto en = memory_icg_enable(driver); !en.is_invalid()) {
            mc.commit_en[mc.clocks.single ? 0 : static_cast<size_t>(raw) / Ntype::Memory_port_stride] = en;
            continue;
          }
          if (!memory_clock_shape_ok(driver)) {
            // An EXCLUDED memory never has its clock modelled: its reads are
            // shared free symbols and its next state is not built (below).
            if (mc.ignored) {
              continue;
            }
            // A mixed-edge memory reaches here too: the readers clock its
            // falling ports through an inverter (decision #9).
            return fail_unsupported("memory '" + gu::debug_name(node)
                                    + "' has a derived clock the encoder cannot model (it treats every memory write as "
                                      "landing once per step, with the clock derivation as dead code). Exclude it with "
                                      "'--set formal.ignore_memory="
                                    + ignore_memory_name(node)
                                    + "', which BLACKBOXES its reads and excludes its stored contents from the proof");
          }
        }
      }
    }
    int mtype = -1;
    for (const auto& sink : node.inp_sorted_pins()) {
      auto raw_pid = static_cast<int>(sink.get_port_id());
      std::string pn = Ntype::get_sink_name(Ntype_op::Memory, raw_pid);
      size_t pid = static_cast<size_t>(raw_pid) / Ntype::Memory_port_stride;
      for (const auto& driver : sink.get_driver_pins()) {
        if (pn == "wensize") {
          mc.wensize = static_cast<int>(gu::const_of(driver).to_just_i64());
        } else if (pn == "fwd") {
          mc.fwd = Dlop::clone(gu::const_of(driver));
        } else if (pn == "undef") {
          mc.undef = Dlop::clone(gu::const_of(driver));
        } else if (pn == "update") {
          mc.update = driver;
          mc.is_whole = true;
        } else if (pn == "update_enable") {  // MUST precede ends_with("enable") below
          mc.update_enable = driver;
        } else if (pn == "reset") {
          mc.reset = driver;
        } else if (pn == "initial") {
          if (!gu::memory_image_of(mc.node)) {
            mc.init = driver;  // file preload is symbolic external state
          }
          // File-loaded storage stays symbolic, including memories without
          // an RTL writer. Image contents are a simulation dependency, not a
          // specialization of the native formal proof.
        } else if (pn == "type") {
          if (driver.is_const()) {
            mtype = static_cast<int>(gu::const_of(driver).to_just_i64());
          }
        } else if (pn == "bits" || pn == "size" || pn == "posclk" || ends_with(pn, "clock_pin")) {
          // config / clock: not part of the relational encoding itself; the
          // clock lanes were decoded above (mc.clocks) for multi-clock gating
        } else {
          if (mc.ports.size() <= pid) {
            mc.ports.resize(pid + 1);
          }
          if (ends_with(pn, "addr")) {
            mc.ports[pid].addr = driver;
          } else if (ends_with(pn, "din")) {
            mc.ports[pid].din = driver;
          } else if (ends_with(pn, "enable")) {
            mc.ports[pid].en = driver;
          } else if (ends_with(pn, "rdport")) {
            // A comptime pin: a non-constant driver is not "read port" -- probe
            // it (const_of on a wire is a hard abort).
            mc.ports[pid].rd = driver.is_const() && !gu::const_of(driver).is_known_false();
          }
        }
      }
    }
    // A type==2 array has NO cross-cycle persistence (a runtime-indexed comb
    // array / ROM): its contents are rebuilt each cycle from either the
    // whole-array `update` bus (is_whole) or the comptime `init` constant
    // (per-port-write arrays / ROMs, applied in phase 2), so it gets no shared
    // persistent `a_cur` and no next_mem; reads/read_all see the post-write
    // array (phase 2). This was gated on is_whole, which silently DROPPED the
    // init contents of non-whole type==2 arrays (ROM / mut-array) -> the array
    // stayed a free symbol -> reads diverged across designs -> false refute.
    mc.mtype = mtype;
    mc.is_comb = (mtype == 2);
    for (const auto& e2 : node.out_edges()) {  // read_all is a DRIVER pin (not in inp_sorted_pins)
      if (static_cast<hhds::Port_id>(e2.driver.get_port_id()) == Ntype::Memory_readall_pid) {
        mc.ra_pin = node.get_driver_pin(static_cast<hhds::Port_id>(Ntype::Memory_readall_pid));
        break;
      }
    }
    // Current contents: shared array symbol (collapse) or fresh. A no-write
    // PERSISTENT memory with comptime init is a ROM: its contents are the const
    // init forever (the type==2 path already rebuilds from init each cycle; this
    // is the persistent type==0/1 analogue — sync/async ROM). It must NOT share a
    // free symbol: phase 2 pins its (fresh, PER-DESIGN) a_cur to the init
    // constant. Sharing one symbol and then pinning each side to its own init
    // would be a vacuous proof when the two inits differ; per-design + compared
    // outputs makes equal inits PROVE and differing inits REFUTE.
    Sort asort = tm_.mkArraySort(bv(mc.sig.addr_w), bv(mc.sig.bits));
    // A `$readmem` image is EXTERNALLY LOADABLE state, not a constant: its
    // memory never takes the image's contents (mc.init stays unset), so it is
    // no ROM and starts from the shared array like any uninitialized memory.
    // Two designs loading different files are therefore equal, and an image
    // is never folded to its contents (lhd/tests/readmem_smoke.sh).
    mc.is_rom = (!mc.is_comb && !mc.is_whole && mc.sig.n_wr == 0 && !mc.init.is_invalid());
    if (shared_mems != nullptr && !mc.is_rom) {
      if (auto it = shared_mems->find(mc.key); it != shared_mems->end()) {
        mc.a_cur = it->second;
        mc.a_cur_shared = true;
      }
    }
    if (mc.a_cur.isNull()) {
      mc.a_cur = tm_.mkConst(asort, std::string(prefix) + mc.key);
    }
    // Port memories must retain unknown write data/control across cycles,
    // just like enabled flops. The array starts with the existing shared
    // initial-state relation; only later unknown writes cloud that relation.
    // The plane is LAZY: a memory that has only ever seen known writes carries
    // no knowledge array at all (null = every bit known). An always-zero array
    // chain threaded through every BMC step changes nothing semantically but
    // can turn a trivial bounded proof into a solver timeout.
    if (x_dontcare_ && memory_x_state_ && !mc.is_comb && !mc.is_rom) {
      mc.x_track = true;
      if (auto it = memory_x_state_->find(mc.key); it != memory_x_state_->end()) {
        mc.x_cur = it->second;
      }
    }
    // A ROM or a combinational array starts every encode at its `initial`
    // contents, '?' bits included.
    if (x_dontcare_ && (mc.is_rom || (mc.is_comb && !mc.is_whole))) {
      if (!mc.init.is_invalid() && mc.init.is_const() && gu::const_of(mc.init).has_unknowns()) {
        const auto known = mem_x_fresh(tm_, mc.sig, false, std::string(prefix) + mc.key + ":xei");
        mc.x_cur
            = mem_x_restart(tm_, known, mc.sig, tm_.mkTrue(), bv_const(tm_, mc.sig.bits, 0), fit_x_mask_to(tm_, const_val(mc.init), mc.sig.size * mc.sig.bits));
      }
      mc.x_track = !mc.x_cur.is_null() || (mc.is_comb && ref_undef_exact);
    }
    // Cell write-port count: the `undef`/`fwd` matrices are laid out with THIS
    // stride (bit r*n_wr_cells + w). Phase 2's `n_wr` is the same count
    // (applied_upto gets one entry per non-read port plus a sentinel), so the
    // two agree by construction.
    size_t n_wr_cells = 0;
    for (auto& p : mc.ports) {
      if (!p.rd) {
        ++n_wr_cells;
      }
    }
    // Seed each read port's dout with a fresh symbol at driver pid (n_wr + k).
    int n_rd_pos = 0;
    for (auto& p : mc.ports) {
      if (!p.rd) {
        continue;
      }
      auto dout_dpin = node.get_driver_pin(static_cast<hhds::Port_id>(mc.sig.n_wr + n_rd_pos));
      bool sgn = dout_dpin.is_invalid() ? false : !gu::is_unsign(dout_dpin);
      std::string rk = mc.key + ":rd" + std::to_string(n_rd_pos);
      // type==1 (sync, latency-1): the dout THIS cycle is a REGISTERED value — a
      // current-state symbol seeded from shared_reads (threaded from last cycle),
      // NOT a within-cycle read. Its next-state (select(read-source, addr)) is
      // emitted in phase 2 into out.next_read[rk]. type==0/2 keep a within-cycle
      // fresh var tied to select(...) in phase 2 (latency-0).
      Term fresh;
      Term carried_xm;  // sync read: LAST cycle's X plane, threaded in with the value
      const bool sync_threaded = (mtype == 1 && shared_reads != nullptr);
      if (sync_threaded) {
        if (auto it = shared_reads->find(rk); it != shared_reads->end()) {
          fresh = it->second.term;
          carried_xm = it->second.x_mask;
        }
      }
      if (fresh.isNull() && sync_threaded && !mc.ignored) {
        if (initial_read_ == Initial_read::zero) {
          fresh = bv_const(tm_, mc.sig.bits, 0);
        } else if (initial_read_ == Initial_read::unknown && x_dontcare_) {
          // Initial contents define the array, not its latency-1 output
          // register. That output is undefined until its first actual read.
          carried_xm = tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, mc.sig.bits, 0)});
        }
      }
      if (fresh.isNull()) {
        // BLACKBOXED memory (formal.ignore_memory): mint the dout WITHOUT the
        // per-design `prefix`, so REF and IMPL get the SAME symbol -- the
        // sequence-transducer treatment (pass/lec/README.md §2) applied to a
        // memory, with the premise ASSERTED by the user instead of proven. The
        // symbol must still be fresh per CYCLE: the unroll re-encodes, and a
        // symbol reused across cycles would pin the read to a constant and
        // false-prove a design whose only difference is WHEN the memory changes.
        // Phase 2 skips the tie and the next-state, so nothing constrains it.
        if (mc.ignored) {
          // Take the CALLER-BUILT symbol: cvc5's mkConst does not intern by
          // name, so minting "the same name" on each side yields two DISTINCT
          // free variables and the read diverges per side (a false REFUTE).
          // query.cpp seeds these into shared_bbox / step_bbox, which is the
          // same channel a true blackbox's outputs ride.
          const std::string sk = "ignmem:" + rk;
          if (shared_bbox_ != nullptr) {
            if (auto sit = shared_bbox_->find(sk); sit != shared_bbox_->end()) {
              fresh = sit->second.term;
            }
          }
          if (fresh.isNull()) {
            return fail("memory '" + gu::debug_name(node) + "' is in formal.ignore_memory but its shared read symbol '" + sk
                        + "' was not built; the blackbox would be free PER SIDE and could false-refute");
          }
        } else {
          fresh = tm_.mkConst(bv(mc.sig.bits), std::string(prefix) + rk);
        }
      }
      if (!dout_dpin.is_invalid()) {
        pin2val[dout_dpin.get_occurrence_index()] = Val{fresh, mc.sig.bits, sgn, sync_threaded ? carried_xm : Term{}};
      }
      // ordering="none" (the `undef` matrix): this read has no defined value in
      // a collision window. Mint a deferred X bit-plane symbol NOW and tie it to
      // the collision predicate in phase 2, exactly like the dout value itself —
      // driver_val() hands out COPIES of the Val, and the combinational fixpoint
      // runs between the phases, so a plane attached in phase 2 would arrive
      // after every consumer already snapshotted a plane-less Val.
      //   * only on the REFERENCE side (x_dontcare_): an impl-side plane would
      //     let the implementation mask away its own bugs.
      //   * mtype==1 (registered dout) mints the plane too, but for the NEXT
      //     state: the dout visible THIS cycle is last cycle's registered read,
      //     so the plane visible now is last cycle's plane (`carried_xm`, come
      //     in through shared_reads with the value). `xm` is this cycle's read
      //     plane and leaves through next_read. Without shared_reads the caller
      //     is not threading state at all, so the latency-0 tie below applies
      //     and `xm` IS the visible plane.
      Term xm;
      if (x_dontcare_ && mc.undef && !mc.is_whole && !mc.is_comb && n_wr_cells > 0 && !dout_dpin.is_invalid()) {
        for (size_t w = 0; w < n_wr_cells; ++w) {
          if (mc.undef->bit_test(static_cast<int>(static_cast<size_t>(n_rd_pos) * n_wr_cells + w))) {
            xm = tm_.mkConst(bv(mc.sig.bits), std::string(prefix) + rk + ":xm");
            pin2val[dout_dpin.get_occurrence_index()].x_mask = sync_threaded ? carried_xm : xm;
            break;
          }
        }
      }
      // Disabled reads have an X base value in the RTL; forwarding may still
      // define individual lanes. Attach this plane before consumers are encoded.
      if (x_dontcare_ && xm.isNull() && !dout_dpin.is_invalid() && !p.en.is_invalid() && !p.en.is_known_true()) {
        xm = tm_.mkConst(bv(mc.sig.bits), std::string(prefix) + rk + ":xm");
        pin2val[dout_dpin.get_occurrence_index()].x_mask = sync_threaded ? carried_xm : xm;
      }
      // A non-power-of-two array has addresses with no stored word. Publish
      // their undefined plane before the combinational consumers are encoded.
      if (x_dontcare_ && xm.isNull() && !dout_dpin.is_invalid() && (static_cast<uint64_t>(mc.sig.size) < (uint64_t{1} << mc.sig.addr_w))) {
        xm = tm_.mkConst(bv(mc.sig.bits), std::string(prefix) + rk + ":xm");
        pin2val[dout_dpin.get_occurrence_index()].x_mask = sync_threaded ? carried_xm : xm;
      }
      // The memory's knowledge plane: an entry left unknown by an earlier
      // write (x_cur), or a write this cycle that the read forwards. With
      // neither, every word the read can see is known and no plane is minted.
      bool fwd_write = mc.x_track && ((mc.is_comb && n_wr_cells > 0) || (mc.is_whole && mc.fwd && !mc.fwd->is_known_false()));
      if (mc.x_track && mc.fwd) {
        for (size_t w = 0; w < n_wr_cells && !fwd_write; ++w) {
          fwd_write = mc.fwd->bit_test(static_cast<int>(static_cast<size_t>(n_rd_pos) * n_wr_cells + w));
        }
      }
      if ((!mc.x_cur.is_null() || fwd_write) && xm.isNull() && !dout_dpin.is_invalid()) {
        xm = tm_.mkConst(bv(mc.sig.bits), std::string(prefix) + rk + ":xm");
        pin2val[dout_dpin.get_occurrence_index()].x_mask = sync_threaded ? carried_xm : xm;
      }
      // The IMPLEMENTATION's undefined read (set_undef_read_free): a collision
      // window the `undef` matrix leaves undefined returns a value nothing
      // constrains. Minted here, per encode (so per cycle); phase 2 splices it
      // into the colliding bits of the read value.
      Term xfree;
      if (undef_read_free_ && !x_dontcare_ && !mc.ignored && mc.undef && !mc.is_whole && !mc.is_comb && n_wr_cells > 0 && !dout_dpin.is_invalid()) {
        for (size_t w = 0; w < n_wr_cells; ++w) {
          if (mc.undef->bit_test(static_cast<int>(static_cast<size_t>(n_rd_pos) * n_wr_cells + w))) {
            xfree = tm_.mkConst(bv(mc.sig.bits), std::string(prefix) + rk + ":xv");
            break;
          }
        }
      }
      mc.rd_xfree.push_back(xfree);
      mc.rd_xmask.push_back(xm);
      mc.rd_xcur.push_back(sync_threaded ? carried_xm : Term{});
      mc.rd_fresh.push_back(fresh);
      mc.rd_addr.push_back(p.addr);
      mc.rd_enable.push_back(p.en);
      mc.rd_key.push_back(rk);
      mc.rd_pid.push_back(static_cast<size_t>(&p - mc.ports.data()));
      ++n_rd_pos;
    }
    // Async read_all: registered reflects the CURRENT committed array (computable
    // now from a_cur); combinational reflects the post-update array (deferred to
    // phase 2 via a fresh symbol, like the read douts).
    if (!mc.ra_pin.is_invalid()) {
      bool sgn = !gu::is_unsign(mc.ra_pin);
      int rw = mc.sig.size * mc.sig.bits;
      if (mc.is_comb) {
        mc.ra_fresh = tm_.mkConst(bv(rw), std::string(prefix) + mc.key + ":ra");
        if (mc.x_track) {
          mc.ra_xmask = tm_.mkConst(bv(rw), std::string(prefix) + mc.key + ":rax");
        }
        pin2val[mc.ra_pin.get_occurrence_index()] = Val{mc.ra_fresh, rw, sgn, mc.ra_xmask};
      } else {
        // `x`: read the knowledge state's entries instead of the array's.
        auto whole = [&](const Term& arr, const Mem_x_state* x = nullptr) {
          auto entry = [&](int i) {
            const Term at = bv_const(tm_, mc.sig.addr_w, static_cast<uint64_t>(i));
            return x != nullptr ? mem_x_read(tm_, *x, at) : tm_.mkTerm(Kind::SELECT, {arr, at});
          };
          Term bus = entry(0);  // entry 0 (low bits)
          for (int i = 1; i < mc.sig.size; ++i) {
            bus = tm_.mkTerm(Kind::BITVECTOR_CONCAT, {entry(i), bus});  // CONCAT arg0 = high
          }
          return bus;
        };
        Val ra{whole(mc.a_cur), rw, sgn};
        // The committed contents may carry entries an earlier write under an
        // unknown enable/data left unknown (the reference's knowledge array,
        // threaded as x_cur). A read_all exposes EVERY entry, so it must expose
        // that plane too, exactly like a per-address read port does: dropping
        // it turned "ref entry unknown" into "ref entry = this concrete s0
        // choice", and the impl's own (unpaired) power-on choice then refuted an
        // equivalent netlist (bedrock br_tracker_linked_list_ctrl `head`, a
        // onehot mux over the whole `ll_head` array written under the un-reset
        // br_delay_valid select stage).
        if (mc.x_track && !mc.x_cur.is_null()) {
          ra.x_mask = whole(Term{}, &mc.x_cur);
        }
        pin2val[mc.ra_pin.get_occurrence_index()] = ra;
      }
    }
    mem_cuts.push_back(std::move(mc));
  }

  // An unknown address reads any entry. The other reads keep no plane, so only an address with an unknown bit in its cone
  // gets one. A read that gets one can make the address of another read unknown.
  absl::flat_hash_map<hhds::Occurrence_index, bool> cone_unknown;
  auto may_be_unknown = [&](const hhds::Occurrence_pin& root) -> bool {
    struct Frame {
      hhds::Occurrence_index key;
      std::vector<hhds::Occurrence_pin> drivers;
    };
    std::vector<Frame> path;
    // True when `pin` is unknown by itself; otherwise its cone is left on the path.
    auto enter = [&](const hhds::Occurrence_pin& pin) -> bool {
      if (pin.is_const()) {
        return gu::const_of(pin).has_unknowns();
      }
      if (gu::is_graph_input_pin(pin)) {
        const auto it = out.inputs.find(pin.get_pin_name());
        return it != out.inputs.end() && !never_unknown(it->second.x_mask);
      }
      if (const auto it = pin2val.find(pin.get_occurrence_index()); it != pin2val.end()) {
        return !never_unknown(it->second.x_mask);
      }
      const auto node = pin.get_master_node();
      const auto op = gu::type_op_of(node);
      if (op == Ntype_op::Sub || op == Ntype_op::Memory) {
        return false;
      }
      const auto [seen, fresh] = cone_unknown.try_emplace(node.get_occurrence_index(), false);
      if (!fresh) {
        return seen->second;
      }
      Frame frame{.key = node.get_occurrence_index()};
      bool unknown = op == Ntype_op::Latch;
      for (const auto& sink : node.inp_sorted_pins()) {
        for (const auto& driver : sink.get_driver_pins()) {
          unknown |= (op == Ntype_op::Div || op == Ntype_op::Rem) && Ntype::sink_bank(op, sink.get_port_id()) == 1
                     && (!driver.is_const() || gu::const_of(driver).is_known_false());
          frame.drivers.push_back(driver);
        }
      }
      path.push_back(std::move(frame));
      return unknown;
    };
    bool unknown = enter(root);
    while (!unknown && !path.empty()) {
      if (path.back().drivers.empty()) {
        path.pop_back();
        continue;
      }
      const auto next = path.back().drivers.back();
      path.back().drivers.pop_back();
      unknown = enter(next);
    }
    if (unknown) {
      for (const auto& frame : path) {
        cone_unknown[frame.key] = true;
      }
    }
    return unknown;
  };
  for (bool again = x_dontcare_; again;) {
    again = false;
    cone_unknown.clear();
    for (auto& mc : mem_cuts) {
      for (size_t k = 0; !mc.ignored && k < mc.rd_xmask.size(); ++k) {
        const auto dout = mc.node.get_driver_pin(static_cast<hhds::Port_id>(static_cast<size_t>(mc.sig.n_wr) + k));
        if (!mc.rd_xmask[k].isNull() || dout.is_invalid() || mc.rd_addr[k].is_invalid() || !may_be_unknown(mc.rd_addr[k])) {
          continue;
        }
        mc.rd_xmask[k] = tm_.mkConst(bv(mc.sig.bits), std::string(prefix) + mc.rd_key[k] + ":xm");
        const bool registered = mc.mtype == 1 && shared_reads != nullptr;
        pin2val[dout.get_occurrence_index()].x_mask = registered ? mc.rd_xcur[k] : mc.rd_xmask[k];
        again |= !registered;
      }
    }
  }

  // ---- Combinational nodes. occurrences().nodes(hhds::Node_order::forward) virtual-flattens the design: it
  // descends into every sub-instance body (so a StageReg/ALU instance's internal
  // nodes are visited here) and get_driver_pins() on an occurrence sink resolves
  // drivers across instance
  // boundaries. Flop/Memory state is cut (seeded above), so the combinational
  // graph is ACYCLIC — but occurrences().nodes(hhds::Node_order::forward) can still emit a node before a driver
  // that lives in a loop_break sub-instance emitted earlier (e.g. a register
  // file's combinational read, whose read-address is computed in the parent).
  // So process to a FIXPOINT: a node whose operands are not yet resolved is
  // deferred to a later pass; an acyclic graph converges, and a node still stuck
  // after no-progress is a genuine error (a real comb cycle / missing driver).
  absl::flat_hash_set<hhds::Occurrence_index> done;
  // Resolve a named state-cell sink through the occurrence, so drivers across
  // an instance boundary are threaded into this hierarchy position. Latch pin
  // ids intentionally match Flop pin ids (graph/cell.cpp).
  auto hier_sink_driver = [](const hhds::Occurrence_node& n, std::string_view sink_name) -> hhds::Occurrence_pin {
    auto pid = Ntype::get_sink_pid(Ntype_op::Flop, sink_name);
    for (const auto& sink : n.inp_sorted_pins()) {
      if (sink.get_port_id() != pid) {
        continue;
      }
      for (const auto& driver : sink.get_driver_pins()) {
        return driver;  // the first driver of that sink is the edge the old walk returned
      }
    }
    return {};
  };

  // Timing-only portion of every scheduled state control cone. A nested ICG has
  // `always_latch if (!gclk) held_en <= en`; after gclk becomes a Clock_cell,
  // tolg's Boolean Eq/Xor/Mux chain for `!gclk` must not be encoded as sampled
  // DATA. Cgen can also put that polarity-normalization chain on a flop's
  // `clock_pin`, so use the same control selection as phase_sched: a latch's
  // `enable`, every other state element's `clock_pin`. The phase schedule
  // already absorbs the clock waveform and, when a latch also has a live data
  // guard, records that guard separately.
  //
  // Discover from scheduled clock controls only, and mark only nodes whose own
  // sub-cone reaches a Clock_cell. A data-only branch of `!gclk && en` therefore
  // remains ordinary data and is still available to guard_term(). If a marked
  // node also drives an ordinary data consumer, it deliberately carries no Val
  // and that consumer fails closed below.
  absl::flat_hash_set<hhds::Occurrence_index> clock_control_timing;
  if (phased) {
    absl::flat_hash_map<hhds::Occurrence_index, bool> clock_dep_memo;
    absl::flat_hash_set<hhds::Occurrence_index> clock_dep_visiting;
    auto clock_dependent = [&](auto&& self, const hhds::Occurrence_pin& p) -> bool {
      if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
        return false;
      }
      auto n = p.get_master_node();
      const auto k = n.get_occurrence_index();
      if (auto it = clock_dep_memo.find(k); it != clock_dep_memo.end()) {
        return it->second;
      }
      if (gu::type_op_of(n) == Ntype_op::Clock_cell) {
        clock_dep_memo[k] = true;
        return true;
      }
      // A state output is a DATA boundary.  Walking through all of its sink
      // pins reaches the cell's clock input and would therefore label every
      // ordinary read of that state as clock-derived.  On Minion this marked
      // `reg_sepc_pre[48]` timing-only merely because its Flop is clocked,
      // then refused the unrelated sepc output cone.  Sub/Memory boundaries
      // are likewise not combinational pieces of this latch-enable cone.
      const auto op = gu::type_op_of(n);
      if (gu::is_type_register(n) || op == Ntype_op::Memory || op == Ntype_op::Sub || op == Ntype_op::IO) {
        clock_dep_memo[k] = false;
        return false;
      }
      if (!clock_dep_visiting.insert(k).second) {
        return false;
      }
      bool dep = false;
      for (const auto& sink : n.inp_sorted_pins()) {
        for (const auto& driver : sink.get_driver_pins()) {
          dep |= self(self, driver);
        }
      }
      clock_dep_visiting.erase(k);
      clock_dep_memo[k] = dep;
      return dep;
    };
    auto collect_clock_timing = [&](auto&& self, const hhds::Occurrence_pin& p) -> void {
      if (!clock_dependent(clock_dependent, p)) {
        return;
      }
      auto n = p.get_master_node();
      const auto k = n.get_occurrence_index();
      if (!clock_control_timing.insert(k).second) {
        return;
      }
      for (const auto& sink : n.inp_sorted_pins()) {
        for (const auto& driver : sink.get_driver_pins()) {
          self(self, driver);
        }
      }
    };
    for (auto n : fwd_nodes) {
      const auto op = gu::type_op_of(n);
      if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Latch && op != Ntype_op::Memory) {
        continue;
      }
      auto pit = phase_plan_->ep.find(box_node_key(n));
      if (pit == phase_plan_->ep.end()) {
        continue;
      }
      if (op == Ntype_op::Latch) {
        if (!pit->second.clock_role_latch) {
          continue;
        }
        collect_clock_timing(collect_clock_timing, livehd::latch_contract::sink_driver_hier(n, "enable"));
      } else {
        collect_clock_timing(collect_clock_timing, livehd::latch_contract::sink_driver_hier(n, "clock_pin"));
      }
    }
  }

  bool progress = true;
  unsigned int budget_tick = 0;  // throttles the per-node allowance check
  while (progress) {
    // Budget-aware encode: bail before another full fixpoint pass over the
    // virtually-flattened design — this loop, not cvc5, is the deep-parent time sink.
    if (over_budget()) {
      return exhausted();
    }
    progress = false;
    for (auto node : fwd_nodes) {
      // A single forward_hier pass over a huge flattened design can itself spend
      // the allowance before the while-head re-checks: each node visit is counted
      // work (kEncodeUnitsPerNode), checked every 1024 nodes.
      livehd::work_clock::charge(kEncodeUnitsPerNode);
      if ((++budget_tick & 0x3ff) == 0 && over_budget()) {
        return exhausted();
      }
      auto op = gu::type_op_of(node);

      // Skip nodes with no consumers (cgen does the same). A memory with no read
      // ports is unobservable (its contents are never sampled) -> sound to skip.
      // Use stored connectivity for this early dead-node elimination. The
      // occurrence view resolves edges to hierarchy leaves; a parent producer
      // feeding a callee input can therefore have no occurrence-level out edge
      // even though the callee consumer resolves that producer through its own
      // sink's get_driver_pins(). Encoding an extra unreachable node is harmless;
      // skipping a live producer is not.
      if (!node.base_node().has_out_edges()) {
        continue;
      }
      // Flops were cut above (Q seeded; next-state emitted below) — skip the cell.
      if (op == Ntype_op::Flop) {
        continue;
      }
      if (phased && op == Ntype_op::Latch) {
        const bool preview_forward = forwards_preview(node);
        if (!is_transparent_latch(node) && !preview_forward) {
          continue;  // scheduled state endpoint, cut with the flops above
        }
        if (done.contains(node.get_occurrence_index())) {
          continue;
        }
        hhds::Occurrence_pin dd;
        for (const auto& sink : node.inp_sorted_pins()) {
          if (sink.get_port_id() != Ntype::get_sink_pid(Ntype_op::Latch, "din")) {
            continue;
          }
          for (const auto& driver : sink.get_driver_pins()) {
            dd = driver;  // first driver of the din sink == the first edge the old walk saw
            break;
          }
          break;  // that `break` left the WHOLE walk
        }
        if (preview_forward) {
          if (auto arm = transparent_arm(node); !arm.is_invalid()) {
            dd = arm;
          }
        }
        if (dd.is_invalid()) {
          return fail("transparent latch '" + gu::debug_name(node) + "' has no din");
        }
        bool bok = true;
        Val dv = driver_val(dd, bok);
        if (!bok) {
          continue;  // operand not ready yet; the fixpoint comes back to it
        }
        auto qp = node.get_driver_pin(0);
        int qw = gu::real_width(qp);
        if (qw == 0) {
          qw = 1;
        }
        Val qv{fit(dv, qw), qw, !gu::is_unsign(qp)};
        qv.x_mask = fit_x_mask_to(tm_, dv, qw);
        if (preview_forward) {
          const auto& pe = phase_plan_->ep.at(box_node_key(node));
          if (pe.guard_key.empty() || pe.live_guard) {
            return fail_unsupported("gated-off latch forwarding has no sampled clock guard");
          }
          const auto gate = gate_level(tm_, seed_state(pe.guard_key, 1, false));
          const Term& enabled = gate.on;
          const Term gate_unknown = gate.unknown(tm_);
          const Val& stored = deferred_preview_state.at(qp.get_occurrence_index());
          const Term differ = gate_unknown.isNull() ? Term{} : tm_.mkTerm(Kind::BITVECTOR_XOR, {stored.term, qv.term});
          qv.term = tm_.mkTerm(Kind::ITE, {enabled, stored.term, qv.term});
          if (!stored.x_mask.isNull() || !qv.x_mask.isNull() || !gate_unknown.isNull()) {
            const Term stored_x = stored.x_mask.isNull() ? bv_const(tm_, qw, 0) : stored.x_mask;
            const Term live_x = qv.x_mask.isNull() ? bv_const(tm_, qw, 0) : qv.x_mask;
            qv.x_mask = tm_.mkTerm(Kind::ITE, {enabled, stored_x, live_x});
            if (!gate_unknown.isNull()) {
              const Term merged = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_OR, {stored_x, live_x}), differ});
              qv.x_mask = tm_.mkTerm(Kind::ITE, {gate_unknown, merged, qv.x_mask});
            }
          }
        } else if (undef_free || ref_undef_exact) {
          // An unknown gate passes `din` or keeps an older value: an unknown one.
          if (auto gate = hier_sink_driver(node, "enable"); !gate.is_invalid() && gate.is_const() && gu::const_of(gate).has_unknowns()) {
            if (undef_free) {
              qv.term = fresh_undef(qw);
            } else {
              qv.x_mask = tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, qw, 0)});
            }
          }
        }
        pin2val[qp.get_occurrence_index()] = qv;
        done.insert(node.get_occurrence_index());
        progress = true;
        continue;
      }
      // Memory is cut in two phases (read douts seeded before this loop, writes +
      // dout-tie emitted after) — like a flop. Skip the cell here.
      if (op == Ntype_op::Memory) {
        continue;
      }

      // Still out of scope: Fflop (no reset model yet), latches.
      if (op == Ntype_op::Fflop || op == Ntype_op::Latch) {
        return fail_unsupported("sequential op '" + std::string(Ntype::get_name(op)) + "' not supported yet (M2 = Flop only)");
      }
      if (done.contains(node.get_occurrence_index())) {
        continue;  // already encoded in an earlier fixpoint pass
      }
      // Sub (instance) flattening (M5): encode the def inline with its inputs
      // bound to this instance's input Vals, and wire its outputs onto this
      // instance's output pins. Combinational defs only (e.g. ABC standard cells);
      // anything unresolved or stateful keeps the sound `Sub -> fail`.
      if (op == Ntype_op::Sub) {
        auto sub_io = node.get_subnode_io();
        // Proven-module collapse (formal.lec.collapse): a def the driver already proved
        // equivalent is FORCED to the blackbox path even if it could be flattened,
        // so the parent stops re-solving its internals. query.cpp's shared-bbox
        // builder applies the identical predicate so the box's outputs are shared,
        // and forward_hier(opaque) does NOT descend into it (so the body below is
        // not double-encoded). Matched case-sensitively (name policy).
        const bool force_collapse = collapse_defs_ != nullptr && sub_io != nullptr && collapse_defs_->count(std::string(sub_io->get_name())) > 0;

        // A design sub-instance whose body lives in the graph library is DESCENDED
        // into by forward_hier (its internal nodes are visited and the occurrence
        // sink's get_driver_pins() threads its boundary), so encode nothing here. Only a sub NOT in the
        // library (an ABC cell-model from sub_lib_, or a true blackbox) — or one
        // FORCE-COLLAPSED, which forward_hier left undescended — is handled inline.
        if (node.get_subnode_graph() != nullptr && !force_collapse) {
          continue;
        }
        absl::flat_hash_map<hhds::Port_id, std::string> in_name;
        absl::flat_hash_map<hhds::Port_id, int> in_pw;  // declared input-port real width
        absl::flat_hash_map<hhds::Port_id, std::string> out_name;
        for (const auto& d : sub_io->get_input_pin_decls()) {
          in_name[sub_io->get_input_port_id(d.name)] = d.name;
          // Literal declared width of the port the BLACKBOX receives on. A driver
          // wider than this is truncated by the port connection, so the miter must
          // compare only these bits. (DeclaredIoPin.bits is the literal bus width,
          // already in the same units as the encoder's real_width here.)
          in_pw[sub_io->get_input_port_id(d.name)] = static_cast<int>(d.bits);
        }
        for (const auto& d : sub_io->get_output_pin_decls()) {
          out_name[sub_io->get_output_port_id(d.name)] = d.name;
        }
        const auto sub_def = node.get_subnode_graph();

        // Resolve to a *combinational* def for inline flattening (M5): only when a
        // resolution library is supplied AND the def has no state. Otherwise the
        // instance is a BLACKBOX and is collapsed below (shared outputs / mitered
        // inputs) — sound when both designs carry the corresponding instance.
        hhds::Graph* def = nullptr;
        if (!force_collapse && sub_lib_ != nullptr && sub_depth_ <= 32) {
          if (auto git = sub_lib_->find(node.get_subnode_gid()); git != sub_lib_->end() && git->second != nullptr) {
            def = git->second;
            for (auto dn : def->body().nodes(hhds::Node_order::forward)) {  // combinational defs only (sound)
              auto dop = gu::type_op_of(dn);
              if (dop == Ntype_op::Flop || dop == Ntype_op::Fflop || dop == Ntype_op::Latch || dop == Ntype_op::Memory) {
                def = nullptr;  // stateful -> not flattenable -> fall through to blackbox
                break;
              }
            }
          }
        }

        if (def != nullptr) {
          // Bind the instance inputs by NAME and encode the def inline.
          Io_name_map<Val> bound;
          bool sub_deferred = false;
          for (const auto& sink : node.inp_sorted_pins()) {
            for (const auto& driver : sink.get_driver_pins()) {
              auto nit = in_name.find(sink.get_port_id());
              if (nit == in_name.end()) {
                return fail("Sub instance '" + gu::debug_name(node) + "' input pin has no IO name");
              }
              bool sok = true;
              Val v = driver_val(driver, sok);
              if (!sok) {
                sub_deferred = true;  // input not yet encoded — retry next fixpoint pass
                break;
              }
              bound[nit->second] = v;
            }
            if (sub_deferred) {
              break;  // the old edge walk's `break` left the WHOLE walk
            }
          }
          if (sub_deferred) {
            continue;
          }
          ++sub_depth_;
          Encoded sub_out = encode(def, &bound, std::format("{}{}.", prefix, static_cast<uint64_t>(node.get_debug_nid())));
          --sub_depth_;
          if (!sub_out.ok) {
            if (sub_out.budget_exhausted) {
              return exhausted();
            }
            // A refusal inside the child IS a refusal of the parent (the parent's
            // encoding is incomplete for the same non-budget reason), so carry the
            // classification across the boundary instead of demoting it to a
            // budget-out.
            const std::string msg = "Sub def '" + std::string(def->get_name()) + "' encode failed: " + sub_out.error;
            return sub_out.unsupported ? fail_unsupported(msg) : fail(msg);
          }
          out.free_undef.insert(out.free_undef.end(), sub_out.free_undef.begin(), sub_out.free_undef.end());
          for (const auto& e : node.out_edges()) {
            auto dp = e.driver;
            auto nit = out_name.find(dp.get_port_id());
            if (nit == out_name.end()) {
              return fail("Sub instance '" + gu::debug_name(node) + "' output pin has no IO name");
            }
            auto oit = sub_out.outputs.find(nit->second);
            if (oit == sub_out.outputs.end()) {
              return fail("Sub def '" + std::string(def->get_name()) + "' has no output '" + nit->second + "'");
            }
            pin2val[dp.get_occurrence_index()] = oit->second;
          }
          done.insert(node.get_occurrence_index());
          progress = true;
          continue;
        }

        // ---- BLACKBOX COLLAPSE (two-phase). The cross-design correspondence key
        // comes from query.cpp's box-correspondence builder (set_box_keys):
        // name-first instance pairing with an occurrence fallback, computed ONCE
        // over both designs so neither traversal order nor declaration order can
        // mispair interchangeable instances. (Without a map — a bare Encoder
        // user — fall back to the legacy per-def occurrence counter.) A stateless
        // collapsed PROVEN leaf takes the pairing-free Comb_box path instead: no
        // correspondence at all, congruence over shared per-def UFs (see
        // encode.hpp). The OUTPUTS need only the state cut (a state-aware Moore
        // box) or nothing (a stateless box) — NEVER the current inputs — so emit
        // them on the FIRST visit, before the inputs resolve. This breaks a false
        // combinational cycle where a collapsed stage register's output must be
        // available to resolve its own (stall-fed) input. The input-dependent
        // bbin compare points / UF-tie equalities + next-state are deferred to a
        // later pass (synthetic, read by no combinational node, so they block none).
        std::string nk = box_node_key(node);
        std::string defname(sub_io->get_name());
        std::string bk;
        const State_box* sbox = nullptr;
        const Comb_box* cbox = nullptr;
        if (comb_boxes_ != nullptr) {
          if (auto it = comb_boxes_->find(defname); it != comb_boxes_->end()) {
            cbox = &it->second;
          }
        }
        if (auto okit = bb_outkey.find(nk); okit == bb_outkey.end()) {
          if (box_keys_ != nullptr) {
            auto kit = box_keys_->find(nk);
            if (kit == box_keys_->end()) {
              // The builder walks the same hierarchy with the same blackbox
              // predicate, so a miss means the walks drifted apart. Degrading
              // silently (an unshared / mis-keyed box) risks a WRONG verdict in
              // either direction — fail loudly instead; the engine reports the
              // encode error as INCONCLUSIVE.
              return fail("blackbox Sub '" + gu::debug_name(node) + "' (def '" + defname
                          + "') missing from the box-correspondence map (builder/encoder walk drift)");
            }
            bk = kit->second;
          } else {
            bk = defname + "#" + std::to_string(bbox_occ[defname]++);  // legacy: encoder-local occurrence order
          }
          bb_outkey[nk] = bk;
          if (state_boxes_ != nullptr) {
            if (auto it = state_boxes_->find(bk); it != state_boxes_->end()) {
              sbox = &it->second;
            }
          }
          if (cbox != nullptr) {  // pairing-free stateless box: fresh per-instance outputs, tied to UF(inputs) in phase 2
            for (const auto& e : node.out_edges()) {
              auto dp = e.driver;
              auto nit = out_name.find(dp.get_port_id());
              std::string port = nit != out_name.end() ? nit->second : std::to_string(dp.get_port_id());
              // LOCAL width + LOCAL signedness: the Val models the pin this side's
              // parent actually reads, and downstream fit_to extends by is_signed —
              // adopting the other side's (union) signedness would model BOTH sides
              // extending identically and false-PROVE a real sign-vs-zero-extension
              // divergence downstream of the leaf. The UF codomain stays the union
              // width; phase 2 fits the application down to this local width.
              int ow = gu::real_width(dp);
              if (ow == 0) {
                ow = 1;
              }
              bool osgn = !gu::is_unsign(dp);
              Val ov;
              if (cbox->in_w == 0) {
                // A no-input leaf is a constant: same def => same value, so the
                // outputs share ONE per-(def,port) symbol (see Comb_box) — refit
                // to the local pin width/sign for the same reason as above.
                if (auto cit = cbox->out_const.find(port); cit != cbox->out_const.end()) {
                  ov = Val{fit(cit->second, ow), ow, osgn};
                } else {
                  ov = Val{tm_.mkConst(bv(ow), std::string(prefix) + "cb:" + bk + ":" + port), ow, osgn};  // unshared (sound)
                }
              } else {
                // NOT shared across the designs: sharing without the bbin input
                // obligations would be an unjustified equality. The phase-2 UF tie
                // provides the (pairing-free) congruence instead.
                // NO x_mask is minted here even under formal.lec.gold_x=ignore: a box is
                // X-opaque, and smearing the outputs whenever ANY input might be X
                // makes every downstream compare vacuous — a false PROVEN that no
                // fallback ever re-examines (the flat confirmation fires only on
                // REFUTED). Leaving the mask empty is the PASS-sound choice: an X
                // reaching the box at worst makes the UF applications differ, and
                // that spurious refute IS flat-confirmed (the flat encode carries
                // the precise per-cone X planes).
                ov = Val{tm_.mkConst(bv(ow), std::string(prefix) + "cb:" + bk + ":" + port), ow, osgn};
              }
              pin2val[dp.get_occurrence_index()] = ov;
            }
          } else if (sbox != nullptr) {  // state-aware: outputs are MOORE — UF_out(state).
            Val S = seed_state(std::string("\x01") + "leafstate:" + bk, sbox->state_w, false);
            bb_state_sym[nk] = S;
            for (const auto& e : node.out_edges()) {
              auto dp = e.driver;
              auto nit = out_name.find(dp.get_port_id());
              std::string port = nit != out_name.end() ? nit->second : std::to_string(dp.get_port_id());
              auto ofn = sbox->out_fn.find(port);
              if (ofn == sbox->out_fn.end()) {
                return fail("state box for '" + defname + "' has no output UF for port '" + port + "'");
              }
              int ow = sbox->out_w.count(port) ? sbox->out_w.at(port) : std::max(1, gu::real_width(dp));
              Val bov{tm_.mkTerm(Kind::APPLY_UF, {ofn->second, S.term}), ow, !gu::is_unsign(dp)};
              // Deliberately NO x_mask (see the Comb_box note above): smearing a
              // Moore output whenever the abstract state might hold an X made every
              // downstream compare vacuous — a false PROVEN with no fallback. An X
              // divergence at worst refutes spuriously, which the driver's flat
              // confirmation re-solves with the precise per-cone X planes.
              pin2val[dp.get_occurrence_index()] = bov;
            }
          } else {  // stateless: outputs are shared free symbols.
            for (const auto& e : node.out_edges()) {
              auto dp = e.driver;
              auto nit = out_name.find(dp.get_port_id());
              std::string port = nit != out_name.end() ? nit->second : std::to_string(dp.get_port_id());
              std::string key = bk + ":" + port;
              Val ov;
              if (shared_bbox_ != nullptr) {
                if (auto it = shared_bbox_->find(key); it != shared_bbox_->end()) {
                  ov = it->second;
                  // The output BITS are shared; their sign is this side's pin
                  // (as for a top input and the Comb_box path): the union sign
                  // would extend the same bits identically on both sides and
                  // false-PROVE a sign-vs-zero-extension divergence downstream.
                  ov.is_signed = !gu::is_unsign(dp);
                }
              }
              if (ov.term.isNull()) {  // fallback (query should have pre-built it): fresh
                int w = gu::real_width(dp);
                if (w == 0) {
                  w = 1;
                }
                ov = Val{tm_.mkConst(bv(w), "bb:" + key), w, !gu::is_unsign(dp)};
              }
              pin2val[dp.get_occurrence_index()] = ov;
            }
          }
          progress = true;
        } else {
          bk = okit->second;
          if (state_boxes_ != nullptr) {
            if (auto it = state_boxes_->find(bk); it != state_boxes_->end()) {
              sbox = &it->second;
            }
          }
        }

        // Phase 2: resolve the inputs; defer (blocking no one — outputs are out)
        // until they ALL resolve, then emit the bbin compare points + next-state.
        Io_name_map<Val> bb_in_by_port;
        bool all_in = true;
        for (const auto& sink : node.inp_sorted_pins()) {
          const auto pid = sink.get_port_id();
          for (const auto& driver : sink.get_driver_pins()) {
            bool sok = true;
            Val v = driver_val(driver, sok);
            if (!sok && sub_def != nullptr) {
              // Resolve the callee's clock interface only on the exceptional
              // timing-only path. Most boxes have ordinary encoded inputs; doing
              // a recursive interface scan for every one of them made large
              // hierarchy encodes needlessly quadratic. The shared cache keeps
              // the remaining probes one-per-definition.
              const auto& clock_input_pids = livehd::latch_contract::clock_input_ports(sub_def, clock_port_cache);
              if (clock_input_pids.contains(static_cast<uint32_t>(pid))) {
                // A collapsed child's CLOCK is a sequence-boundary obligation,
                // not an ordinary read of the clock as data. See
                // clock_box_input above.
                v = clock_box_input(driver, sok, 0);
              }
            }
            if (!sok) {
              all_in = false;
              break;
            }
            auto nit = in_name.find(pid);
            std::string port = nit != in_name.end() ? nit->second : std::to_string(pid);
            // Compare only the bits the blackbox port actually receives (a wider driver
            // is truncated by the connection — see the SRAM addr note).
            if (auto pit = in_pw.find(pid); pit != in_pw.end() && pit->second > 0 && pit->second < v.width) {
              Val tv{fit(v, pit->second), pit->second, v.is_signed};
              tv.x_mask = fit_x_mask_to(tm_, v, pit->second);  // keep the X plane through the truncation
              v = tv;
            }
            bb_in_by_port[port] = v;
          }
          if (!all_in) {
            break;  // the old edge walk's `break` left the WHOLE walk
          }
        }
        if (!all_in) {
          continue;  // inputs not ready; outputs already emitted, so nothing is blocked
        }
        if (cbox != nullptr) {
          // Pairing-free stateless box, phase 2: tie the phase-1 fresh output
          // symbols to UF_def_port(NAME-SORTED input concat). Congruence over the
          // shared per-def UF replaces the bbin obligations entirely — equal
          // inputs anywhere yield equal outputs, no instance pairing to get
          // wrong. (in_w == 0: the outputs are already the shared per-def
          // constants; nothing to tie.)
          if (cbox->in_w > 0) {
            // A connected input the layout does not cover would silently narrow
            // the UF domain — the leaf would be modeled as INDEPENDENT of that
            // input (an obligation dropped with no bbin backstop). The builder
            // unions declared ports with every connected pid-fallback port, so a
            // miss here is walk drift: fail loudly (sound Unknown).
            for (const auto& [port, v] : bb_in_by_port) {
              bool covered = false;
              for (const auto& [pname, pw] : cbox->in_ports) {
                if (pname == port) {
                  covered = true;
                  break;
                }
              }
              if (!covered) {
                return fail("comb box for '" + defname + "' has a connected input '" + port + "' outside its UF input layout (builder/encoder drift)");
              }
            }
            Term in_concat;
            for (const auto& [port, piece_w] : cbox->in_ports) {
              Val pv;
              if (auto it2 = bb_in_by_port.find(port); it2 != bb_in_by_port.end()) {
                pv = it2->second;
              } else {
                pv = Val{undef_free ? fresh_undef(piece_w) : bv_const(tm_, piece_w, 0), piece_w, false};  // unconnected port
              }
              Term piece = fit(pv, piece_w);
              in_concat = in_concat.isNull() ? piece : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {in_concat, piece});
            }
            for (const auto& e : node.out_edges()) {
              auto dp = e.driver;
              auto nit = out_name.find(dp.get_port_id());
              std::string port = nit != out_name.end() ? nit->second : std::to_string(dp.get_port_id());
              auto vit = pin2val.find(dp.get_occurrence_index());
              if (vit == pin2val.end()) {
                continue;  // no phase-1 value (unreachable: phase 1 seeds every out edge)
              }
              auto ofn = cbox->out_fn.find(port);
              if (ofn == cbox->out_fn.end()) {
                return fail("comb box for '" + defname + "' has no output UF for port '" + port + "'");
              }
              // The UF codomain is the cross-design union width; the phase-1
              // symbol is this side's LOCAL pin width. Fit the application down
              // to the local width (connection-truncation semantics).
              int uf_w = cbox->out_w.count(port) ? cbox->out_w.at(port) : vit->second.width;
              bool uf_sgn = cbox->out_sgn.count(port) ? cbox->out_sgn.at(port) : vit->second.is_signed;
              Val app{tm_.mkTerm(Kind::APPLY_UF, {ofn->second, in_concat}), uf_w, uf_sgn};
              out.equalities.emplace_back(vit->second.term, fit(app, vit->second.width));
            }
          }
          done.insert(node.get_occurrence_index());
          progress = true;
          continue;
        }
        for (const auto& [port, v] : bb_in_by_port) {  // inputs = miter compare points
          // A port the proven child never lets reach an output owes nothing
          // (query.cpp, box_dead_inputs: sound for the shared-symbol box only).
          if (sbox == nullptr && box_dead_inputs_ != nullptr && !box_dead_inputs_->empty()
              && box_dead_inputs_->contains(bk.substr(0, bk.find('#')) + ":" + port)) {
            continue;
          }
          if (const char* de = livehd::debug::env<"LHD_LEC_DUMP_ENC">(); de != nullptr && std::string_view(de) == "bbin") {
            std::string ts = v.term.toString();
            if (ts.size() > 700) {
              ts = ts.substr(0, 200) + " ...LEAVES... " + ts.substr(ts.size() - 500);
            }
            std::fprintf(stderr, "[LEC_ENC pfx=%s] bbin %s:%s w=%d xmask=%d term=%s\n", std::string(prefix).c_str(), bk.c_str(), port.c_str(), v.width,
                         v.x_mask.isNull() ? 0 : 1, ts.c_str());
          }
          // The bbin points are OBLIGATIONS (they justify the shared output
          // symbols), not golden outputs: excluding ref-X bits from them (the
          // generic gold_x=ignore compare rule) would let the inputs differ on
          // those bits while the box outputs stay forced equal — a false-PASS
          // channel. Strip the X plane so the obligation compares full values;
          // an X-driven divergence at worst refutes, which is flat-confirmed.
          Val ov2 = v;
          ov2.x_mask = cvc5::Term{};
          out.outputs[std::string("\x02") + "bbin:" + bk + ":" + port] = ov2;
        }
        // Presence marker: a PAIRED box (state-aware or true blackbox) with no
        // connected inputs emits no bbin obligations, so an instance-count
        // mismatch would otherwise be invisible to the unmatched-correspondence
        // gate — its free/shared outputs could then refute (or vacuously prove)
        // with the correspondence looking complete. The marker is a constant on
        // both sides: two-sided it compares trivially equal (the miters skip it
        // as a diff), one-sided it lands in unmatched_* and gates the verdict.
        out.outputs[std::string("\x02") + "bbox:" + bk] = Val{bv_const(tm_, 1, 0), 1, false};
        if (sbox != nullptr) {
          // next-state = UF_next(inputs, state): the state TRANSITION depends on the
          // inputs, but it feeds the state cut a cycle later (no combinational loop).
          // The concat follows the box's NAME-SORTED cross-design layout — NOT this
          // side's decl order, which can be permuted between front-ends (see
          // State_box::in_ports); a port this instance does not drive contributes 0.
          Term in_concat;
          for (const auto& [pname, piece_w] : sbox->in_ports) {
            Val pv;
            if (auto it = bb_in_by_port.find(pname); it != bb_in_by_port.end()) {
              pv = it->second;
            } else {
              pv = Val{undef_free ? fresh_undef(piece_w) : bv_const(tm_, piece_w, 0), piece_w, false};  // unconnected port
            }
            Term piece = fit(pv, piece_w);
            in_concat = in_concat.isNull() ? piece : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {in_concat, piece});
          }
          std::vector<Term> next_args{sbox->next_fn};
          if (sbox->in_w > 0 && !in_concat.isNull()) {
            next_args.push_back(in_concat);
          }
          next_args.push_back(bb_state_sym[nk].term);
          // Deliberately NO x_mask on the next-state (see the Comb_box phase-1
          // note): the old "any X input/state smears the whole next-state
          // unknown" rule became sticky through the BMC state threading and made
          // every later compare of the box's cone vacuous — a false PROVEN with
          // no fallback. An X reaching an opaque box now at worst diverges the
          // UF applications, and that spurious refute is flat-confirmed by the
          // driver with the precise per-cone X planes.
          Val nsv{tm_.mkTerm(Kind::APPLY_UF, next_args), sbox->state_w, false};
          out.outputs[std::string("\x01") + "nxt:\x01leafstate:" + bk] = nsv;
        }
        done.insert(node.get_occurrence_index());
        progress = true;
        continue;
      }

      // A four-microstep schedule knows the root clock's value at every point:
      // low at Close_low/Fall, high at Rise/Close_high. That makes a Clock_cell
      // an exactly encodable Boolean when RTL deliberately reads its output as
      // data inside a latch-control cone. Minion's prim_write_commit_rst_en is
      // the measured shape: `reset || (gated_clock && held_enable)`. The latch
      // is DATA-role because reset can open it asynchronously, so absorbing the
      // whole control as timing would drop reset. Giving the cell its scheduled
      // waveform preserves both terms instead.
      //
      // This is deliberately unavailable in P==1 (`microstep_ < 0`): one step
      // there is an edge, not a level, so a clock monitor has no defined DATA
      // value and must still fail closed.
      if (op == Ntype_op::Clock_cell && phased && !single_step()) {
        auto cell_sink = [&](std::string_view name) -> hhds::Occurrence_pin {
          const auto pid = Ntype::get_sink_pid(Ntype_op::Clock_cell, name);
          for (const auto& sink : node.inp_sorted_pins()) {
            if (sink.get_port_id() != pid) {
              continue;
            }
            for (const auto& driver : sink.get_driver_pins()) {
              return driver;  // first driver of that sink == the first matching edge
            }
          }
          return {};
        };

        Term ref_hot;
        auto ref = cell_sink("clk_ref");
        if (ref.is_invalid()) {
          return fail_unsupported("Clock_cell '" + gu::debug_name(node) + "' has no clk_ref");
        }
        auto ref_root = livehd::latch_contract::control_root(ref, /*stop_at_clock_cell=*/true);
        if (!ref_root.net.is_invalid() && gu::is_graph_input_pin(ref_root.net)) {
          // control_root follows a bit select to the WHOLE input, so on a clock
          // BUS the waveform below is the schedule root's only when the cell
          // reads the SAME bit (a cell on clks[1] beside a root on clks[0] is
          // another clock, not this waveform). Fail closed otherwise.
          if (gu::bits_of(ref_root.net) > 1) {
            const auto cb = clock_input_bit(ref);
            if (!cb || cb->first != gu::pin_name_of(ref_root.net) || cb->second != phase_plan_->root_bus_bit) {
              return fail_unsupported("Clock_cell '" + gu::debug_name(node)
                                      + "' is read as data on a bit of a multi-bit clock input that is not the phase "
                                        "schedule's root bit");
            }
          }
          bool high = microstep_ == static_cast<int>(Phase::Rise) || microstep_ == static_cast<int>(Phase::Close_high);
          high = high != ref_root.inverted;
          ref_hot = tm_.mkBoolean(high);
        } else {
          bool ref_ok = true;
          Val rv = driver_val(ref, ref_ok);
          if (!ref_ok || rv.term.isNull()) {
            continue;  // an inner Clock_cell or wrapper is not encoded yet
          }
          ref_hot = tm_.mkTerm(Kind::DISTINCT, {rv.term, bv_const(tm_, rv.width, 0)});
        }

        Term en_hot = tm_.mkBoolean(true);
        bool en_ok = true;
        for (const auto* name : {"en", "clock_gate_optional_enable"}) {
          const auto en = cell_sink(name);
          if (en.is_invalid()) {
            continue;
          }
          Val ev = driver_val(en, en_ok);
          if (!en_ok || ev.term.isNull()) {
            en_ok = false;
            break;
          }
          const auto hot = tm_.mkTerm(Kind::DISTINCT, {ev.term, bv_const(tm_, ev.width, 0)});
          en_hot = tm_.mkTerm(Kind::AND, {en_hot, hot});
        }
        if (!en_ok) {
          continue;
        }

        bool active_low = false;
        if (auto inv = cell_sink("invert"); inv.is_const()) {
          active_low = !gu::const_of(inv).is_known_false();
        }
        Term level = active_low ? tm_.mkTerm(Kind::OR, {ref_hot, tm_.mkTerm(Kind::NOT, {en_hot})}) : tm_.mkTerm(Kind::AND, {ref_hot, en_hot});
        auto dpin = node.get_driver_pin(0);
        pin2val[dpin.get_occurrence_index()] = Val{tm_.mkTerm(Kind::ITE, {level, bv_const(tm_, 1, 1), bv_const(tm_, 1, 0)}), 1, false};
        done.insert(node.get_occurrence_index());
        progress = true;
        continue;
      }

      // In P==1 a width-mask wrapper sitting ON a clock carries no data value
      // either. A
      // typed 1-bit port read picks up `Get_mask(clk, 1)`, so a gated clock
      // usually reaches its flop THROUGH one of these rather than directly --
      // measured on minion, where every such wrapper became "operand has no
      // encodable driver". Clockness propagates through the identity wrappers,
      // exactly the ones clock_cell_on already walks.
      bool clock_wrapper = false;
      if (op == Ntype_op::Get_mask || op == Ntype_op::Set_mask || op == Ntype_op::Sext || op == Ntype_op::And || op == Ntype_op::Or) {
        clock_wrapper = !clock_cell_on(node.get_driver_pin(0)).cell.is_invalid();
      }
      const bool step_granular_timing = single_step() && (clock_wrapper || clock_control_timing.contains(node.get_occurrence_index()));
      if (op == Ntype_op::Clock_cell || step_granular_timing) {
        // A Clock_cell has NO DATA VALUE. Its output is a CLOCK, and
        // the binding rule is that it may only reach a clock sink -- the flop and
        // memory paths below resolve THROUGH it to a commit condition rather than
        // reading it as a bit. Encoding it as data is precisely the modelling
        // error the cell exists to remove: a gated clock read as a value is
        // indistinguishable from an ungated one to a step-granular encoder.
        //
        // Not an error, just no value: a DATA consumer then fails with "has no
        // encodable driver", which is the honest refusal for the DFT /
        // clock-monitor shape that samples a gated clock.
        done.insert(node.get_occurrence_index());
        progress = true;
        continue;
      }

      auto dpin = node.get_driver_pin(0);
      int W = gu::real_width(dpin);
      if (W == 0) {
        // Comparisons/reductions are 1-bit; default unknown width to that.
        W = 1;
      }
      if (op == Ntype_op::Sum) {
        // One integer sum can have independently sized output realizations.
        // Encode at the largest observed width, then publish each low prefix.
        for (const auto& e : node.out_edges()) {
          W = std::max(W, gu::real_width(e.driver));
        }
      }
      bool out_signed = !gu::is_unsign(dpin);

      // Bucket the operands by sink port BANK, resolving every driver to a Val.
      //
      // Bank, not raw pid: under ONE DRIVER PER SINK PIN (graph/cell.hpp) a
      // commutative cell spends one pid PER OPERAND, and Ntype::sink_bank folds
      // those consecutive pids back to the operand ROLE -- 0/1 for a Sum's
      // add/subtract sides and an LT/GT's a/b, 0 for the single-bank reductions.
      // For every non-banked op it is the identity, so `pid(k)` below keeps
      // naming the same operand it always did.
      //
      // ORDER IS LOAD-BEARING here (`all` is consumed positionally by Concat and
      // by the Mux/Hotmux arms), which is why this is inp_sorted_pins() and not
      // the raw inp_pins(): sorted yields the node-as-pin (port 0) FIRST and then
      // ascending port order -- the exact sequence the retired inp_edges() walked
      // -- whereas the raw list drops port 0 (a banked cell's first operand) and
      // is unordered. get_driver_pins() is plural so a sink with two drivers
      // still contributes two operands, one per old edge.
      absl::flat_hash_map<hhds::Port_id, std::vector<Val>> by_pid;
      std::vector<Val> all;  // in sink-pin (old edge) order
      bool ok = true;
      bool deferred = false;
      for (const auto& sink : node.inp_sorted_pins()) {
        const auto bank = Ntype::sink_bank(op, sink.get_port_id());
        for (const auto& driver : sink.get_driver_pins()) {
          Val v = driver_val(driver, ok);
          if (!ok) {
            deferred = true;  // operand not yet encoded — retry in a later fixpoint pass
            break;
          }
          by_pid[bank].push_back(v);
          all.push_back(v);
        }
        if (deferred) {
          break;  // the old edge walk's `break` left the WHOLE walk
        }
      }
      if (deferred) {
        continue;
      }

      auto pid = [&](hhds::Port_id p) -> const std::vector<Val>& {
        auto it = by_pid.find(p);
        return it == by_pid.end() ? empty_operands : it->second;
      };

      // Filled by the Concat arm and re-read by the X-plane block after the
      // switch. The lane table is the ONLY source of a lane's window width (see
      // the Concat arm), and decoding it a second time down there would pay the
      // whole operand walk again on every packed bus.
      std::vector<gu::Concat_lane> concat_tbl;

      Term result;
      // Div/Rem by zero is X (user ruling 2026-10-09; Icarus: all-x): the
      // value is that of an all-`?` constant (const_val: 0, or a fresh one on
      // the implementation side), and under gold_x=ignore the result is
      // ref-side don't-care while the divisor is 0. cvc5's own x/0 (all ones)
      // and x%0 (x) made the ref disagree with a Verilog side whose constant
      // `x % 0` folded to X.
      Term div_by_zero;

      switch (op) {
        case Ntype_op::And :
        case Ntype_op::Or  :
        case Ntype_op::Xor :
        case Ntype_op::Mult: {
          const auto folded = encode_fold(tm_, op, all, W, out_signed, gu::bits_of(dpin) == 0);
          result = folded.term;
          out_signed = folded.is_signed;
          break;
        }
        case Ntype_op::Sum: {
          // Verilog's own context rule, exactly: an addition is SIGNED iff every
          // operand is signed. The pin's own hint cannot answer -- tolg's
          // bind_result stamps every op output unsigned -- so without this walk a
          // Sum whose value goes negative was zero-extended by its consumer.
          // Measured on tests/equiv/sext_scalar_net: `$signed(w) + b` spans
          // [-9..7], the stamped-unsigned model read -1 at 5 bits as 31 where
          // iverilog says 255 -- and the side lec got wrong was the BASELINE, so
          // an equivalent pair refuted (pass.bitfuzz's re-inferred side carried
          // the accurate sign and exposed the modelling gap).
          //
          // A NON-NEGATIVE constant is transparent, not a veto: cgen emits every
          // constant as a SIGNED literal (`2'sh1`), so in the emitted text it
          // does not demote the expression -- and it zero- and sign-extends
          // alike, so const_val's is_signed=false for it is a modelling
          // convenience, not a sign. (Same stance as cgen's
          // operand_reads_signed.) A negative constant reads signed already.
          //
          // This is NOT the reverted "any operand signed" bitwise rule: ALL
          // matches Verilog's semantics for `+`/`-` exactly, the same way the Or
          // arm above matches `|` and the SRA arm below matches `>>>`.
          {
            bool every = !all.empty();
            bool every_known = true;  // the old edge walk `break`ed out of the WHOLE walk here
            for (const auto& sink : node.inp_sorted_pins()) {
              for (const auto& driver : sink.get_driver_pins()) {
                if (driver.is_const()) {
                  if (gu::const_of(driver).is_negative()) {
                    continue;  // negative literal: signed in the emitted text
                  }
                  continue;  // non-negative constant: sign-transparent
                }
                bool ok2 = true;
                Val v = driver_val(driver, ok2);
                if (!ok2) {
                  every = false;
                  every_known = false;
                  break;
                }
                every &= v.is_signed;
              }
              if (!every_known) {
                break;
              }
            }
            // A sized result carries bitwidth's inferred sign. Signed inputs
            // can produce a non-negative result (e.g. signed(bool) + 2);
            // re-signing its narrowed u2 carrier would turn 2 into -2.
            out_signed |= every && gu::bits_of(dpin) == 0;
          }
          Term add_acc;
          for (const auto& v : pid(0)) {  // "a" pins: added
            Term t = fit(v, W);
            add_acc = add_acc.isNull() ? t : tm_.mkTerm(Kind::BITVECTOR_ADD, {add_acc, t});
          }
          if (add_acc.isNull()) {
            add_acc = bv_const(tm_, W, 0);
          }
          for (const auto& v : pid(1)) {  // "b" pins: subtracted
            add_acc = tm_.mkTerm(Kind::BITVECTOR_SUB, {add_acc, fit(v, W)});
          }
          result = add_acc;
          break;
        }
        case Ntype_op::Div:
        case Ntype_op::Rem: {
          if (pid(0).size() != 1 || pid(1).size() != 1) {
            return fail(op == Ntype_op::Div ? "Div expects single a/b drivers" : "Rem expects single a/b drivers");
          }
          // A divisor that is a non-zero constant needs no undefined value.
          const auto& divisor = pid(1)[0].term;
          const bool never_zero = divisor.isBitVectorValue() && divisor.getBitVectorValue(2).contains('1');
          auto div = encode_div(tm_, pid(0)[0], pid(1)[0], W, op == Ntype_op::Rem, undef_free && !never_zero ? fresh_undef(W) : Term{});
          result = div.value;
          div_by_zero = div.by_zero;
          break;
        }
        case Ntype_op::Not: {
          if (all.empty()) {
            return fail("Not has no operand");
          }
          result = tm_.mkTerm(Kind::BITVECTOR_NOT, {fit(all[0], W)});
          break;
        }
        case Ntype_op::Rxor    :
        case Ntype_op::Popcount: {
          const int count = gu::reduction_count(node);
          result = encode_count(tm_, op, pid(0), count, W);
          if (result.isNull()) {
            return fail("reduction missing value operand");
          }
          break;
        }
        case Ntype_op::Ror: {
          // reduction-OR: 1 iff any input bit set.
          Term concat;
          for (const auto& v : all) {
            concat = concat.isNull() ? v.term : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {concat, v.term});
          }
          if (concat.isNull()) {
            return fail("Ror has no operand");
          }
          int cw = 0;
          for (const auto& v : all) {
            cw += v.width;
          }
          result = fit(Val{pred_to_bv(tm_.mkTerm(Kind::DISTINCT, {concat, bv_const(tm_, cw, 0)})), 1, false}, W);
          break;
        }
        case Ntype_op::EQ:
        case Ntype_op::LT:
        case Ntype_op::GT: {
          const auto pred = encode_comparison(tm_, op, op == Ntype_op::EQ ? all : pid(0), pid(1));
          if (pred.isNull()) {
            return fail(op == Ntype_op::EQ ? "EQ has no operand" : "LT/GT missing a/b operand");
          }
          // A rewrite can put a predicate on the wider pin of the Mux it replaces.
          result = fit(Val{pred_to_bv(pred), 1, false}, W);
          break;
        }
        case Ntype_op::SHL: {
          if (pid(0).empty()) {
            return fail("SHL missing a");
          }
          const Val& a = pid(0)[0];
          Term acc;
          // `b` is a SINGLE-driver, self-determined unsigned amount (the runtime
          // multi-driver one-hot form was removed; graph/cell.cpp). The loop is
          // defensive: it also gives the zero-driver identity (no amount => `a`)
          // that pass/abc/abc_blast.hpp shares.
          for (const auto& b : pid(1)) {
            Term sh = encode_shift(tm_, a, b, W, /*left=*/true);
            acc = acc.isNull() ? sh : tm_.mkTerm(Kind::BITVECTOR_OR, {acc, sh});
          }
          result = acc.isNull() ? fit(a, W) : acc;
          // Verilog's rule for a shift: the result's sign is the LEFT operand's
          // (the amount never counts). Same walk-through as the SRA arm below and
          // for the same reason -- the pin's own hint is stamped unsigned by
          // tolg's bind_result, so a shifted NEGATIVE value was zero-extended by
          // its consumer. Measured on tests/equiv/signed_shift_widen: `sa << ua`
          // with sa = -4 was materialized at its 10-bit stamped width as 1020 and
          // zero-extended into the 16-bit output where iverilog says 65532 -- on
          // the BASELINE side of the miter, so an equivalent pair refuted once
          // pass.bitfuzz gave the other side the accurate sign.
          out_signed |= pid(0)[0].is_signed && gu::bits_of(dpin) == 0;
          break;
        }
        case Ntype_op::SRA: {
          if (pid(0).empty() || pid(1).empty()) {
            return fail("SRA missing a/b");
          }
          const Val& a = pid(0)[0];
          result = encode_shift(tm_, a, pid(1)[0], W, /*left=*/false);
          // An arithmetic shift PRESERVES the operand's sign, so the result is
          // signed whenever `a` is -- and the pin's own hint cannot say so, since
          // tolg's bind_result drops it on every op output. cgen already carries
          // exactly this walk-through (operand_reads_signed recurses into an SRA's
          // `a`); without the same rule here a CHAINED right shift demoted its
          // OUTER shift to logical, because the inner SRA's result Val said
          // unsigned. Measured on tests/equiv/shift_nested_sra: `((a >>> b) >>> b)
          // ^ (a << b)` at a = -72, b = 1 encoded 30 where both iverilog and our
          // own emitted Verilog say 158 -- and the side lec got wrong was the
          // hand-written GOLDEN, on all 1024 input pairs of which the two designs
          // agree.
          out_signed |= a.is_signed && gu::bits_of(dpin) == 0;
          break;
        }
        case Ntype_op::Sext: {
          if (pid(0).empty() || pid(1).empty()) {
            return fail("Sext missing a/pos (node " + gu::debug_name(node) + ": a " + std::to_string(pid(0).size()) + ", pos " + std::to_string(pid(1).size())
                        + ")");
          }
          const Val& a = pid(0)[0];
          // pos must be a constant we can read.
          hhds::Occurrence_pin pos_pin;
          for (const auto& sink : node.inp_sorted_pins()) {
            if (sink.get_port_id() != 1) {
              continue;
            }
            for (const auto& driver : sink.get_driver_pins()) {
              pos_pin = driver;  // first driver of that sink == the first matching edge
              break;
            }
            break;  // that `break` left the WHOLE walk
          }
          if (pos_pin.is_invalid() || !pos_pin.is_const()) {
            return fail_unsupported("Sext with non-constant position not supported (M1)");
          }
          Dlop posc = gu::const_of(pos_pin);
          if (!posc.is_just_i64()) {
            return fail_unsupported("Sext position too wide (M1)");
          }
          int pos = static_cast<int>(posc.to_just_i64());
          if (pos < 1) {
            return fail_unsupported("Sext position out of range (M1)");
          }
          // pos may exceed the operand's stored width: the bits at/above a.width
          // are a's natural extension (sign-replicated if signed, else zero), so
          // widen `a` to cover [0,pos) rather than failing on an out-of-range
          // slice (mirrors the Get_mask handling above). fit() extends per a's
          // sign, so a[pos-1] then reads the correct new sign bit.
          Term aw = (pos > a.width) ? fit(a, pos) : a.term;
          Term low = (pos == a.width) ? a.term : bv_extract(tm_, aw, pos - 1, 0);
          if (W <= pos) {
            result = (W == pos) ? low : bv_extract(tm_, low, W - 1, 0);
          } else {
            auto op2 = tm_.mkOp(Kind::BITVECTOR_SIGN_EXTEND, {static_cast<uint32_t>(W - pos)});
            result = tm_.mkTerm(op2, {low});
          }
          break;
        }
        case Ntype_op::Get_mask: {
          if (pid(0).empty()) {
            return fail("Get_mask missing a");
          }
          const Val& a = pid(0)[0];
          const auto range = gu::bit_range(node);
          if (!range) {
            return fail_unsupported("Get_mask requires constant lo/hi endpoints");
          }
          const auto [rb, re] = *range;
          // Bits at/above the operand width are its sign/zero extension (matching
          // the bit-blast's per-bit extension, lec.md bit-width trap), so widen
          // `a` to cover [rb,re) rather than failing on an out-of-range slice.
          Term aw = re > a.width ? fit(a, re) : a.term;
          Term slice = bv_extract(tm_, aw, re - 1, rb);
          Val sv{slice, re - rb, false};
          result = fit(sv, W);
          break;
        }
        case Ntype_op::Set_mask: {
          const auto range = gu::bit_range(node);
          if (!range) {
            // Loop-body endpoints can remain symbolic until the enclosing loop
            // binds its index. Encode the same shift/bitwise insertion as tolg.
            if (pid(0).empty() || pid(2).empty() || pid(3).empty() || pid(4).empty()) {
              return fail("Set_mask missing a/value/lo/hi");
            }
            for (auto operand : {0, 2, 3, 4}) {
              if (!pid(operand)[0].x_mask.isNull()) {
                return fail_unsupported("symbolic Set_mask with X-valued operands");
              }
            }
            const int cw = std::max({W, pid(2)[0].width + 1, pid(3)[0].width + 1});
            auto low = fit(pid(2)[0], cw);
            auto high = fit(pid(3)[0], cw);
            auto ones = tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, cw, 0)});
            auto below_hi = tm_.mkTerm(Kind::BITVECTOR_NOT, {tm_.mkTerm(Kind::BITVECTOR_SHL, {ones, high})});
            auto above_lo = tm_.mkTerm(Kind::BITVECTOR_SHL, {ones, low});
            auto mask = tm_.mkTerm(Kind::BITVECTOR_AND, {below_hi, above_lo});
            auto placed = tm_.mkTerm(Kind::BITVECTOR_SHL, {fit(pid(4)[0], cw), low});
            auto kept = tm_.mkTerm(Kind::BITVECTOR_AND, {fit(pid(0)[0], cw), tm_.mkTerm(Kind::BITVECTOR_NOT, {mask})});
            auto inserted = tm_.mkTerm(Kind::BITVECTOR_AND, {placed, mask});
            result = fit(Val{tm_.mkTerm(Kind::BITVECTOR_OR, {kept, inserted}), cw, false}, W);
            break;
          }
          if (pid(0).empty()) {
            return fail("Set_mask missing a");
          }
          const Val& a = pid(0)[0];
          const int Wm = std::max(1, W);
          const auto [rb, re] = *range;
          if (rb >= Wm) {
            result = fit(a, Wm);  // replaced region entirely above the result
            break;
          }
          auto& vvec = pid(Ntype::get_sink_pid(op, "value"));
          if (vvec.empty()) {
            return fail("Set_mask missing value");
          }
          int re_c = std::min(re, Wm);
          Term aw = fit(a, Wm);
          std::vector<Term> parts;  // MSB first
          if (re_c < Wm) {
            parts.push_back(bv_extract(tm_, aw, Wm - 1, re_c));  // unchanged high bits of a
          }
          parts.push_back(fit(vvec[0], re_c - rb));  // value's low bits fill the masked window
          if (rb > 0) {
            parts.push_back(bv_extract(tm_, aw, rb - 1, 0));  // unchanged low bits of a
          }
          Term r = parts.front();
          for (size_t k = 1; k < parts.size(); ++k) {
            r = tm_.mkTerm(Kind::BITVECTOR_CONCAT, {r, parts[k]});
          }
          result = fit(Val{r, Wm, false}, W);  // result pin's declared width
          break;
        }
        case Ntype_op::Concat: {
          // SMT-LIB has a native concat, and that is the whole point of the cell:
          // the Set_mask chain it replaces encodes as one nested insert per lane
          // (a 62-deep tower for a wide bus), all of which the bit-blaster then
          // has to see through to prove the assembly is a permutation of its
          // inputs. Here it is one term.
          //
          // The lane table comes from the SHARED decoder: a lane's window width is
          // an explicit operand precisely because it is NOT recoverable from the
          // driver (bits_of is an upper bound that bitwidth/cprop narrow freely,
          // and the value's significant bits are narrower still). Re-deriving a
          // width here would shift every lane above the one it got wrong -- a
          // silent miscompile that reads as a legitimate refutation. Empty means
          // malformed: fail closed rather than encode a shorter bus.
          concat_tbl = gu::concat_lanes(node.base_node());
          if (concat_tbl.empty()) {
            return fail_unsupported("malformed Concat (missing or non-constant lane width operand) (M1)");
          }
          Term acc;
          int total = 0;
          for (size_t i = 0; i < concat_tbl.size(); ++i) {
            auto& lv = pid(static_cast<hhds::Port_id>(2 * i));  // lane i value = sink pid 2i
            if (lv.empty()) {
              return fail("Concat lane " + std::to_string(i) + " has no value driver");
            }
            // out = SUM_i (value_i mod 2^w_i) << offset_i -- each lane occupies
            // its OWN window, so a negative lane lands as its two's-complement
            // pattern (-1 at w=3 is 0b111). fit() extends per the lane's own
            // sign, which IS `mod 2^w`. An over-wide driver truncates here, per
            // the Concat cell contract; the explicit window still fixes every
            // neighboring lane's offset, so no lane can shift.
            Term lt = fit(lv[0], concat_tbl[i].width);
            acc = acc.isNull() ? lt : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {acc, lt});
            total += concat_tbl[i].width;
          }
          // The result is always non-negative and carries exactly sum(w) bits.
          // Widen-only, never narrow: an
          // under-stamped pin (or an unstamped one, defaulted to W=1 above) would
          // otherwise silently drop the most significant lanes.
          W = std::max(W, total);
          out_signed = false;
          result = fit(Val{acc, total, false}, W);
          break;
        }
        case Ntype_op::AttrSet: {
          // pass-through of the parent driver (pid0).
          if (pid(0).empty()) {
            return fail("AttrSet without parent driver");
          }
          result = fit(pid(0)[0], W);
          break;
        }
        case Ntype_op::Hotmux: {
          const auto inputs = gu::hotmux_inputs(node);
          if (gu::bits_of(dpin) == 0) {
            for (const auto& [p, values] : by_pid) {
              if (!gu::is_hotmux_control(p, inputs.arms.size() * 2) && !values.empty()) {
                W = std::max(W, values.front().width);
              }
            }
          }
          // Every (control, value) pid must have a driver. `hotmux_inputs` only
          // debug-ASSERTS the contiguous pid layout, so a gapped cell reaching a
          // release build must fail closed here rather than index pid()'s empty
          // vector (the same guard every other arm in this switch carries).
          for (size_t k = 0; k <= inputs.arms.size(); ++k) {
            const bool last = k == inputs.arms.size();
            if (last && inputs.fallback.is_invalid()) {
              break;
            }
            if (pid(static_cast<hhds::Port_id>(2 * k)).empty() || (!last && pid(static_cast<hhds::Port_id>(2 * k + 1)).empty())) {
              return fail("Hotmux missing a control/value driver");
            }
          }
          result = inputs.fallback.is_invalid() ? tm_.mkBitVector(static_cast<uint32_t>(W), 0)
                                                : fit(pid(static_cast<hhds::Port_id>(2 * inputs.arms.size()))[0], W);
          for (size_t k = inputs.arms.size(); k-- > 0;) {
            const auto& control = pid(static_cast<hhds::Port_id>(2 * k))[0];
            auto cond = tm_.mkTerm(Kind::DISTINCT, {control.term, tm_.mkBitVector(static_cast<uint32_t>(control.width), 0)});
            result = tm_.mkTerm(Kind::ITE, {cond, fit(pid(static_cast<hhds::Port_id>(2 * k + 1))[0], W), result});
          }
          break;
        }
        case Ntype_op::Mux: {
          // pid0 = selector; values on pid 1..N.
          if (pid(0).empty()) {
            return fail("Mux missing selector");
          }
          const Val& sel = pid(0)[0];
          std::vector<Val> arms;
          for (hhds::Port_id p = 1;; ++p) {
            auto it = by_pid.find(p);
            if (it == by_pid.end()) {
              break;
            }
            arms.push_back(it->second.front());
          }
          if (arms.empty()) {
            return fail("Mux has no arms");
          }
          // The result pin is the Mux contract. A typed result may deliberately
          // be narrower than an arm, in which case selecting that arm truncates
          // it to W bits. fit() below models both that truncation and extension;
          // do not widen W from producer metadata and defeat the sink type.
          //
          // UNSTAMPED is not "1 bit", though: `W` was defaulted to 1 above for a
          // pin with no bits attribute at all (readers that size a `casez`
          // result from the SELECTOR, pass.bitfuzz which deliberately strips the
          // stamp). Truncating whole data arms to bit 0 there is a silent false
          // verdict, so an unstamped pin takes its width from its arms.
          if (gu::bits_of(dpin) == 0) {
            for (const auto& a : arms) {
              W = std::max(W, a.width);
            }
          }
          // default else = last arm (covers in-range exactly + out-of-range det.)
          result = fit(arms.back(), W);
          for (int k = static_cast<int>(arms.size()) - 2; k >= 0; --k) {
            Term cond = mux_arm_cond(tm_, sel.term, sel.width, k);
            result = tm_.mkTerm(Kind::ITE, {cond, fit(arms[k], W), result});
          }
          break;
        }
        default: return fail_unsupported("unsupported op '" + std::string(Ntype::get_name(op)) + "' (M1)");
      }

      if (result.isNull()) {
        return fail("op '" + std::string(Ntype::get_name(op)) + "' produced no term");
      }
      Val out_val{result, W, out_signed};
      if (x_dontcare_) {
        // Undef bit-plane propagation (formal.lec.gold_x=ignore, REF side). Exact for
        // Mux/Hotmux (an ITE over the arms' planes — the invalid-payload idiom
        // `valid ? data : X` stays checkable on the valid path); conservative
        // whole-value smear for every other op with an unknown operand.
        bool any_undef = false;
        for (const auto& v : all) {
          if (!never_unknown(v.x_mask)) {
            any_undef = true;
            break;
          }
        }
        if (any_undef) {
          auto zero_w = tm_.mkBitVector(static_cast<uint32_t>(W), 0);
          auto ones_w = tm_.mkTerm(Kind::BITVECTOR_NOT, {zero_w});
          if (op == Ntype_op::Hotmux) {
            const auto inputs = gu::hotmux_inputs(node);
            const auto last = static_cast<hhds::Port_id>(2 * inputs.arms.size());
            const bool fallback = !inputs.fallback.is_invalid();
            Term u = fallback ? plane_of(tm_, pid(last)[0], W) : Term{};
            Term rest = fallback ? fit(pid(last)[0], W) : zero_w;  // the value the lower arms give, for an unknown control
            const bool open = std::ranges::any_of(std::views::iota(size_t{0}, inputs.arms.size()),
                                                  [&](size_t k) { return !never_unknown(pid(static_cast<hhds::Port_id>(2 * k))[0].x_mask); });
            for (size_t k = inputs.arms.size(); k-- > 0;) {
              const auto& control = pid(static_cast<hhds::Port_id>(2 * k))[0];
              const auto& value = pid(static_cast<hhds::Port_id>(2 * k + 1))[0];
              const auto active = any_bit(tm_, control.term, control.width);
              const auto arm = fit(value, W);
              const auto arm_x = plane_of(tm_, value, W);
              Term selected = select_plane(tm_, active, arm_x, u, W);
              if (!never_unknown(control.x_mask)) {
                // This arm or the ones below.
                selected = select_plane(tm_, unknown_level(tm_, control), either_plane(tm_, arm, arm_x, rest, u), selected, W);
              }
              u = selected;
              if (open) {
                rest = tm_.mkTerm(Kind::ITE, {active, arm, rest});
              }
            }
            out_val.x_mask = u;
          } else if (op == Ntype_op::Mux) {
            const Val& sel = pid(0)[0];
            std::vector<Val> arms;
            for (hhds::Port_id p = 1;; ++p) {
              auto it = by_pid.find(p);
              if (it == by_pid.end()) {
                break;
              }
              arms.push_back(it->second.front());
            }
            if (arms.empty()) {
              out_val.x_mask = ones_w;
            } else {
              out_val.x_mask = mux_x_plane(tm_, sel, arms, result, W);
            }
          } else if (op == Ntype_op::Set_mask && gu::bit_range(node).has_value() && !pid(Ntype::get_sink_pid(op, "value")).empty() && !pid(0).empty()) {
            // Insert the value's X plane into precisely the same windows as its
            // value bits. A non-null plane can evaluate to zero after previous
            // inserts; treating its presence as whole-word X hides real errors.
            auto plane = [&](const Val& v, int width) {
              Term x = fit_x_mask_to(tm_, v, width);
              return x.isNull() ? tm_.mkBitVector(static_cast<uint32_t>(width), 0) : x;
            };
            Term ax = plane(pid(0)[0], W);
            const auto [begin, high] = *gu::bit_range(node);
            const int end = std::min(high, W);
            if (begin < end) {
              Term inserted = plane(pid(Ntype::get_sink_pid(op, "value"))[0], std::max(1, end - begin));
              if (end < W) {
                inserted = tm_.mkTerm(Kind::BITVECTOR_CONCAT, {bv_extract(tm_, ax, W - 1, end), inserted});
              }
              if (begin > 0) {
                inserted = tm_.mkTerm(Kind::BITVECTOR_CONCAT, {inserted, bv_extract(tm_, ax, begin - 1, 0)});
              }
              ax = inserted;
            }
            out_val.x_mask = ax;
          } else if (Term gx = exact_get_mask_x_plane(tm_, node, op, pid(0), W); !gx.isNull()) {
            // A bit-EXTRACT is exact on the X plane for exactly the reason the
            // Concat arm below is: unknowns are POSITIONAL, so a slice keeps the
            // plane of the bits it actually reads and nothing else. The
            // conservative smear marked the WHOLE slice unknown, so reading any
            // window of a bus that carries an unknown ANYWHERE made every
            // extracted bit X -- and an output assembled from such slices then
            // compares NOTHING, i.e. a false PROVEN. That is `lec_combarray`'s
            // corrupted chunk: `mem[b][63:32] = din[b][31:0]` differs from the
            // golden in bits the unknown fill never reaches, yet the whole
            // 128-bit `dout` came back don't-care and the miter was vacuous.
            out_val.x_mask = gx;
          } else if (Term sx = exact_sext_x_plane(tm_, node, op, pid(0), W); !sx.isNull()) {
            // Sign extension is positional too: the replicated copies are unknown
            // exactly when the kept sign bit is (that is what fit_x_mask_to's
            // signed branch already does for a plain width fit).
            out_val.x_mask = sx;
          } else if (op == Ntype_op::Concat && !concat_tbl.empty()) {
            // A Concat is EXACT on the X plane, and it has to be: unknowns here are
            // POSITIONAL, so a lane's unknown bits belong in that lane's window and
            // nowhere else. The conservative smear below would mark the whole
            // assembled bus unknown -- the same false-PROVEN mechanism the Set_mask
            // arm above documents (an output whose every bit reads X compares
            // NOTHING), and a Concat IS the output-assembly cell, so smearing it
            // would relight that bug on every packed bus rather than on the readers'
            // per-bit Set_mask idiom alone.
            Term xacc;
            int xw = 0;
            for (size_t i = 0; i < concat_tbl.size(); ++i) {
              const int lw = concat_tbl[i].width;
              auto& lv = pid(static_cast<hhds::Port_id>(2 * i));
              Term lx;
              if (!lv.empty()) {
                // The plane must extend the way the VALUE did (fit() in the arm
                // above): a sign-extended lane replicates an unknown msb, a
                // zero-extended one appends known-0 bits.
                lx = fit_x_mask_to(tm_, lv[0], lw);
              }
              if (lx.isNull()) {
                lx = tm_.mkBitVector(static_cast<uint32_t>(lw), 0);  // fully known lane
              }
              xacc = xacc.isNull() ? lx : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {xacc, lx});
              xw += lw;
            }
            // Any over-wide unsigned pin stamp is known zero above the concat.
            out_val.x_mask = xacc.isNull() ? zero_w : fit(Val{xacc, xw, false}, W);
          } else if (op == Ntype_op::Not && !all.empty()) {
            // Bitwise NOT preserves the unknown positions exactly.
            out_val.x_mask = fit_x_mask_to(tm_, all.front(), W);
          } else if (op == Ntype_op::And || op == Ntype_op::Or || op == Ntype_op::Xor) {
            // Exact per-lane four-state propagation. XOR is unknown wherever
            // any operand is unknown. AND/OR additionally honor their
            // controlling values (0 & X == 0, 1 | X == 1); the previous
            // whole-word smear discarded those known results and let real LEC
            // mismatches hide behind an unrelated X lane.
            Term any_x;
            Term controlled;
            for (const auto& v : all) {
              const Term vx = plane_of(tm_, v, W);
              any_x = or_planes(tm_, any_x, vx);
              if (op != Ntype_op::Xor) {
                const Term value = fit(v, W);
                Term ctrl = op == Ntype_op::And ? tm_.mkTerm(Kind::BITVECTOR_NOT, {value}) : value;
                if (!vx.isNull()) {
                  ctrl = tm_.mkTerm(Kind::BITVECTOR_AND, {ctrl, tm_.mkTerm(Kind::BITVECTOR_NOT, {vx})});
                }
                controlled = or_planes(tm_, controlled, ctrl);
              }
            }
            out_val.x_mask = op == Ntype_op::Xor ? any_x : tm_.mkTerm(Kind::BITVECTOR_AND, {any_x, tm_.mkTerm(Kind::BITVECTOR_NOT, {controlled})});
          } else if ((op == Ntype_op::SHL || op == Ntype_op::SRA) && !pid(0).empty()) {
            out_val.x_mask = shift_x_plane(tm_, pid(0)[0], pid(1), W, op == Ntype_op::SHL);
          } else if (op == Ntype_op::Sum || op == Ntype_op::Mult) {
            // An unknown bit reaches its own position and the ones above it.
            Term any_x;
            for (const auto& v : all) {
              any_x = or_planes(tm_, any_x, plane_of(tm_, v, W));
            }
            out_val.x_mask = tm_.mkTerm(Kind::BITVECTOR_OR, {any_x, tm_.mkTerm(Kind::BITVECTOR_NEG, {any_x})});
          } else if (op == Ntype_op::EQ || op == Ntype_op::LT || op == Ntype_op::GT || op == Ntype_op::Ror) {
            // The bits above a one-bit result are known zeros.
            if (const Term unknown = predicate_unknown(tm_, op, all); !unknown.isNull()) {
              out_val.x_mask = fit(Val{pred_to_bv(unknown), 1, false}, W);
            }
          } else {
            // any operand dynamically unknown anywhere -> whole result unknown
            Term any;
            for (const auto& v : all) {
              if (never_unknown(v.x_mask)) {
                continue;
              }
              const Term nz = any_bit(tm_, v.x_mask, v.width);
              any = any.isNull() ? nz : tm_.mkTerm(Kind::OR, {any, nz});
            }
            out_val.x_mask = tm_.mkTerm(Kind::ITE, {any, ones_w, zero_w});
          }
        }
        if (!div_by_zero.isNull()) {
          auto zero_w = tm_.mkBitVector(static_cast<uint32_t>(W), 0);
          auto ones_w = tm_.mkTerm(Kind::BITVECTOR_NOT, {zero_w});
          auto zero_mask = tm_.mkTerm(Kind::ITE, {div_by_zero, ones_w, zero_w});
          out_val.x_mask = out_val.x_mask.isNull() ? zero_mask : tm_.mkTerm(Kind::BITVECTOR_OR, {out_val.x_mask, zero_mask});
        }
      }
      if (op == Ntype_op::Sum && !node.out_edges().empty()) {
        for (const auto& e : node.out_edges()) {
          const int declared = gu::real_width(e.driver);
          const int width = declared > 0 ? declared : W;
          Val value{fit(out_val, width), width, declared > 0 ? !gu::is_unsign(e.driver) : out_val.is_signed};
          value.x_mask = fit_x_mask_to(tm_, out_val, width);
          pin2val[e.driver.get_occurrence_index()] = value;
        }
      } else {
        pin2val[dpin.get_occurrence_index()] = out_val;
      }
      {
        if (!dbg_nodes.empty()) {
          uint64_t nid = static_cast<uint64_t>(node.get_debug_nid());
          if (dbg_nodes.count(nid)) {
            out.outputs[std::string("\x03"
                                    "dbg:")
                        + std::string(prefix) + std::to_string(nid)] = Val{result, W, out_signed};
          }
        }
      }
      done.insert(node.get_occurrence_index());
      progress = true;
    }
  }
  // Fixpoint converged. Any combinational node still unresolved is a genuine
  // structural error (a real combinational cycle, or a driver the encoder can't
  // build) — surface it instead of silently dropping logic.
  for (auto node : fwd_nodes) {
    auto op = gu::type_op_of(node);
    if (!node.base_node().has_out_edges() || op == Ntype_op::Flop || op == Ntype_op::Memory) {
      continue;
    }
    if (phased && op == Ntype_op::Latch) {
      continue;  // scheduled state endpoint, cut like a Flop (Q seeded, next-state emitted)
    }
    if (op == Ntype_op::Sub && node.get_subnode_graph() != nullptr) {
      continue;  // descended
    }
    if (!done.contains(node.get_occurrence_index())) {
      // Diagnose the ROOT of the stall, not the first undone node in walk
      // order: follow undone operands until either (a) a node repeats — a real
      // word-level cycle, print its members — or (b) a node whose blocking
      // operand is not another undone node (an unmapped input-pin name, an
      // opaque driver, ...), print that operand.
      std::vector<std::string> chain;
      absl::flat_hash_set<hhds::Occurrence_index> seen;
      auto cur = node;
      bool diagnosed = false;
      std::string diag;
      while (!diagnosed) {
        if (!seen.insert(cur.get_occurrence_index()).second) {
          diag = "WORD-LEVEL CYCLE through: ";
          for (const auto& c : chain) {
            diag += c + " -> ";
          }
          diag += diagnostic_node_name(g, cur);
          diagnosed = true;
          break;
        }
        chain.push_back(diagnostic_node_name(g, cur));
        bool hopped = false;
        // `stop_walk` is NOT `diagnosed`: the graph-input arm below sets
        // `diagnosed` and then keeps walking, so only the two arms that used to
        // `break` out of the flat edge list may leave BOTH of these loops.
        bool stop_walk = false;
        for (const auto& sink : cur.inp_sorted_pins()) {
          for (const auto& drv : sink.get_driver_pins()) {
            if (drv.is_const()) {
              continue;
            }
            if (gu::is_graph_input_pin(drv)) {
              std::string in_name{drv.get_pin_name()};
              if (!out.inputs.contains(in_name)) {
                diag = "input pin '" + in_name + "' of '" + gu::debug_name(cur) + "' is not among the declared inputs";
                diagnosed = true;
              }
              continue;
            }
            // Seeded state outputs are resolved even though state cells never
            // enter `done`. Following their D inputs invents a combinational
            // cycle through an ordinary register feedback path.
            bool drv_ok = true;
            (void)driver_val(drv, drv_ok);
            if (drv_ok) {
              continue;
            }
            auto mn = drv.get_master_node();
            if (!done.contains(mn.get_occurrence_index())) {
              cur = mn;
              hopped = true;
              stop_walk = true;
              break;  // follow the first undone operand
            }
            // A producer can be structurally "done" without carrying a DATA
            // value: Clock_cell and the identity wrappers on its output are
            // deliberately timing-only.  If such a pin reaches an ordinary
            // data operator, driver_val() is still unresolved even though the
            // producer node is in `done`.  Calling that "all operands resolved"
            // hides the exact edge which crossed from the clock domain into the
            // data cone (and made Minion's intpipe_csr_file look like an
            // inexplicable deferred Mux/Or). Diagnose the missing pin directly.
            if (!drv_ok) {
              diag = "data input of '" + gu::debug_name(cur) + "' is driven by timing-only or unencoded pin '" + gu::debug_name(mn) + "' (op "
                     + std::string(Ntype::get_name(gu::type_op_of(mn))) + ", key " + missing_driver_text() + ")";
              diag += "; consumer inputs{";
              bool first = true;
              for (const auto& isink : cur.inp_sorted_pins()) {
                for (const auto& idrv : isink.get_driver_pins()) {
                  if (!first) {
                    diag += ", ";
                  }
                  first = false;
                  diag += "p" + std::to_string(static_cast<int>(isink.get_port_id())) + "=" + gu::debug_name(idrv.get_master_node()) + ":"
                          + std::string(Ntype::get_name(gu::type_op_of(idrv.get_master_node())));
                }
              }
              diag += "}; consumer outputs{";
              first = true;
              for (const auto& oe : cur.out_edges()) {
                if (!first) {
                  diag += ", ";
                }
                first = false;
                diag += gu::debug_name(oe.sink.get_master_node()) + ":" + std::string(Ntype::get_name(gu::type_op_of(oe.sink.get_master_node()))) + ".p"
                        + std::to_string(static_cast<int>(oe.sink.get_port_id()));
              }
              diag += "}";
              diagnosed = true;
              stop_walk = true;
              break;
            }
          }
          if (stop_walk) {
            break;  // both of the old `break`s left the WHOLE edge walk
          }
        }
        if (diagnosed) {
          break;
        }
        if (!hopped) {
          diag = "'" + gu::debug_name(cur) + "' has all operands resolved yet never encoded (deferred op?)";
          diagnosed = true;
        }
      }
      // A REFUSAL, not a give-up: the encoder cannot ORDER this cone (a real
      // word-level combinational cycle, or a driver it cannot build), and no
      // amount of extra budget changes that. It must therefore ride
      // `unsupported`, which hard-fails by NAME unconditionally
      // (exit 7, "could not decide"). It must NOT ride `nothing_compared`:
      // the driver maps that to `equiv_fail` (exit 10, "here is a
      // counterexample"), so flagging it there would report a structural
      // refusal — and, worse, a plain `formal.work_budget` budget-out — as a
      // DISPROOF, with a headline claiming the module is empty. rc 7 and rc 10
      // must never be conflated (pass/lec/tests/lec_verdict_policy_test.sh).
      return fail_unsupported("operand of '" + gu::debug_name(node)
                              + "' has no encodable driver (combinational cycle?); root: " + diag
                              + " [an lg: input must have been through pass.legalize: re-run `lhd compile ... --emit-dir lg:`"
                                " on it if a producer skipped the compile pipeline]");
    }
  }

  // ---- Property obligations (gated: set_emit_props). Each `fproperty`
  // Sub carries a 1-bit `cond` sink plus "<kind>\x1f<loc>\x1f<msg>" in its name
  // attr (see graph_util::fproperty_module_name). Its cond CONE was encoded by
  // the fixpoint above (the cone nodes have out-edges; the fproperty itself has
  // none and was skipped), so the cond driver resolves here. Emit it as a
  // synthetic output "\x04prop:<occ>\x1f<kind>\x1f<loc>\x1f<msg>" — occ is a
  // walk-order counter, deterministic across repeated encodes of the same graph,
  // so the engine's per-cycle encodes agree on which property is which.
  if (emit_props_) {
    // Resolve the cond driver across instance boundaries via the HIER sink
    // pins (get_driver_of_sink_name stops at a sub's GraphIO pin).
    const auto cond_of = [](const auto& node, const auto& sio) {
      const auto cond_pid = sio->get_input_port_id("cond");
      hhds::Occurrence_pin cond_drv;
      for (const auto& sink : node.inp_sorted_pins()) {
        if (sink.get_port_id() != cond_pid) {
          continue;
        }
        for (const auto& driver : sink.get_driver_pins()) {
          cond_drv = driver;  // first driver of that sink == the first matching edge
          break;
        }
        break;  // that `break` left the WHOLE walk
      }
      return cond_drv;
    };
    // The contract of each module with no body: the assumes that read its
    // outputs, each by its digest with the module known by name alone. And the
    // assumes that read each state element, the same way.
    auto [bcit, bfresh] = box_context_memo_.try_emplace(std::to_string(reinterpret_cast<uintptr_t>(g)));
    if (bfresh) {
      absl::flat_hash_map<std::string, std::vector<std::string>> read_by;
      for (auto node : fwd_nodes) {
        const auto sio = gu::type_op_of(node) == Ntype_op::Sub ? node.get_subnode_io() : nullptr;
        if (sio == nullptr || sio->get_name() != gu::fproperty_module_name) {
          continue;
        }
        const auto nm = gu::node_name_of(node);
        if (!is_assume_kind(nm.substr(0, nm.find('\x1f')))) {
          continue;
        }
        const auto cond_drv = cond_of(node, sio);
        if (cond_drv.is_invalid()) {
          continue;
        }
        const auto boxes = cone_boxes(cond_drv);
        if (boxes.empty()) {
          continue;
        }
        const auto d = cone_digest_over({cond_drv});
        for (const auto& b : boxes) {
          read_by[b].push_back(d);
        }
      }
      for (auto& [b, ds] : read_by) {
        std::sort(ds.begin(), ds.end());
        std::string text = "read by";
        for (const auto& d : ds) {
          text += " " + d;
        }
        bcit->second.emplace(b, std::move(text));
      }
    }
    out.box_context = bcit->second;
    int prop_occ = 0;
    for (auto node : fwd_nodes) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      auto sio = node.get_subnode_io();
      if (sio == nullptr || sio->get_name() != gu::fproperty_module_name) {
        continue;
      }
      const auto cond_drv = cond_of(node, sio);
      const int occ = prop_occ++;  // count even a skipped prop: keys stay walk-stable
      if (cond_drv.is_invalid()) {
        continue;  // unconnected cond: nothing to prove (tolg never emits this)
      }
      bool ok = true;
      Val cv = driver_val(cond_drv, ok);
      if (!ok) {
        return fail("fproperty '" + gu::debug_name(node) + "' cond has no encodable driver");
      }
      auto nm = gu::node_name_of(node);
      std::string raw = nm.empty() ? std::string{"assert"} : std::string{nm};
      out.outputs[std::string("\x04") + "prop:" + std::to_string(occ) + "\x1f" + raw] = cv;
      {
        const auto mk = std::to_string(reinterpret_cast<uintptr_t>(g)) + ":" + std::to_string(occ);
        auto [cit, cfresh] = cone_memo_.try_emplace(mk);
        if (cfresh) {
          cit->second.first = cone_of(cond_drv, cit->second.second);
        }
        out.prop_cone[occ] = cit->second.first;
        out.prop_cone_inputs[occ] = cit->second.second;
        auto [dit, fresh] = digest_memo_.try_emplace(mk);
        if (fresh) {
          dit->second = cone_digest_over({cond_drv}, &bcit->second);
        }
        out.prop_cone_digest[occ] = dit->second;
        auto [fit, ffresh] = footprint_memo_.try_emplace(mk);
        if (ffresh) {
          fit->second = cone_footprint_over({cond_drv});
        }
        out.prop_footprint[occ] = fit->second;
      }
      // Which assumes are ACTIVE hypotheses (see Encoded::prop_active_assume).
      // Record the decision by occ so the design-assumption asserter never has to
      // re-derive it from the name alone.
      //   * `assume_nocheck` is an environment contract BY SPELLING: the user
      //     declared it never to be checked, so it holds whether or not
      //     pass.formal ran. Gating it on `proven` silently dropped every assume
      //     on a side built at O0 (or a `lg:` library loaded straight into lec),
      //     turning a contract-excluded input into a REFUTED counterexample.
      //   * a CHECKED `assume` still needs the `proven` stamp — undischarged, it
      //     would restrict the compared space without justification.
      // Note the spelling rule deliberately survives pass.formal RETRACTING a
      // jointly-contradictory set (which clears `proven` so the runtime checks
      // come back): lec must still assert the pair, see the UNSAT hypothesis set
      // and report CONTRADICTORY rather than hand out an ordinary verdict.
      const std::string_view raw_kind{std::string_view{raw}.substr(0, raw.find('\x1f'))};
      // A `proven` stamped by the hierarchy preflight (kFormalAssumeHier) holds
      // only under the parents' bindings in the design that stamped it; it does
      // not license restricting the compared space of this def on its own.
      const bool proven_here = gu::has_proven(node.base_node()) && gu::proven_of(node.base_node()) != gu::kFormalAssumeHier;
      if (is_assume_kind(raw_kind) && (raw_kind == "assume_nocheck" || proven_here)) {
        out.prop_active_assume.insert(occ);
      }
      // A Sub occurrence's path includes the site itself.  Consequently a
      // property authored in the selected root has exactly one step (the
      // fproperty site) and no instance path, while a property in a child has
      // the parent call-site step(s) followed by the fproperty site.
      const auto steps = node.get_occurrence_index().path.steps();
      if (steps.size() > 1) {
        // Name only the containing occurrence.  get_hier_name() includes the
        // fproperty site's packed "kind<US>loc<US>msg" name, which is useful
        // for graph debugging but is not an instance path and leaks delimiter
        // bytes into diagnostics.  Build the parent path explicitly and keep
        // anonymous sites distinguishable with a stable definition fallback.
        std::string instance;
        auto* lib = g->get_io() ? g->get_io()->get_library() : nullptr;
        for (size_t si = 0; si + 1 < steps.size(); ++si) {
          const auto& step = steps[si];
          std::string segment;
          if (lib != nullptr) {
            if (auto parent = lib->get_graph(step.subnode.gid)) {
              auto site = parent->get_node(hhds::Class_index{step.subnode.value});
              if (site.is_valid() && !site.get_name().empty()) {
                segment = std::string{site.get_name()};
              }
            }
          }
          if (segment.empty()) {
            segment = "@" + std::to_string(static_cast<uint64_t>(step.subnode.gid)) + ":" + std::to_string(static_cast<uint64_t>(step.subnode.value));
          }
          if (step.ordinal) {
            segment += "__li" + std::to_string(*step.ordinal);
          }
          if (!instance.empty()) {
            instance += '.';
          }
          instance += segment;
        }
        out.prop_instance.emplace(occ, std::move(instance));
      }

      // R1 Phase 2 — the optional raw GUARD of a property written inside an
      // `if`/`match` arm, emitted as "\x04guard:<occ>" so prove_properties can
      // ask whether the antecedent is ever satisfiable (a guard that can never
      // hold makes `guard implies cond` trivially Proven — true, but it checked
      // nothing). DIAGNOSTIC ONLY: `cond` above already carries the folded
      // implication, so dropping this emission can never change a verdict, and
      // every failure path below simply omits it. The distinct `guard:` prefix
      // is invisible to both `\x04prop:` parsers.
      if (!sio->has_input("guard")) {
        continue;
      }
      const auto guard_pid = sio->get_input_port_id("guard");
      hhds::Occurrence_pin guard_drv;
      for (const auto& sink : node.inp_sorted_pins()) {
        if (sink.get_port_id() != guard_pid) {
          continue;
        }
        for (const auto& driver : sink.get_driver_pins()) {
          guard_drv = driver;  // first driver of that sink == the first matching edge
          break;
        }
        break;  // that `break` left the WHOLE walk
      }
      if (guard_drv.is_invalid()) {
        continue;  // unguarded property: nothing to report
      }
      bool gok = true;
      Val gv = driver_val(guard_drv, gok);
      if (gok) {
        out.outputs[std::string("\x04") + "guard:" + std::to_string(occ)] = gv;
      }
    }
  }

  // ---- Submodule port taps (gated: set_port_taps). For every Sub
  // instance whose hier name was requested, emit each resolvable input/output
  // port value as a synthetic output "\x05tap:<inst>.<port>", fitted to the
  // port DECLARATION's width — the same width the verify CLI types the monitor
  // input with, so a formal block binds a submodule port exactly like a top
  // output. Best-effort per port: an unconnected / unresolved port simply has
  // no tap (the CLI validated the referenced names upfront; the engine's bind
  // step fails loudly if a referenced tap is missing).
  if (port_taps_ != nullptr && !port_taps_->empty()) {
    for (auto node : fwd_nodes) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      // PHYSICAL occurrence path: unique and never empty for an instance. A
      // logical name would collide for two transparent instances (and be
      // empty for one at the top), so taps are keyed like the CLI binds them.
      const std::string hname{node.get_hier_name()};
      if (!port_taps_->contains(hname)) {
        continue;
      }
      auto sio = node.get_subnode_io();
      if (sio == nullptr) {
        continue;
      }
      auto emit_tap = [&](const std::string& port, const Val& v, int decl_w, bool decl_sgn) {
        const int w = decl_w > 0 ? decl_w : (v.width > 0 ? v.width : 1);
        out.outputs["\x05tap:" + hname + "." + port] = Val{fit(v, w), w, decl_sgn};
      };
      // INPUT ports: the parent-side driver, resolved across the instance
      // boundary via the HIER sink pins (the fproperty cond pattern).
      for (const auto& d : sio->get_input_pin_decls()) {
        const auto pid = sio->get_input_port_id(d.name);
        hhds::Occurrence_pin drv;
        for (const auto& sink : node.inp_sorted_pins()) {
          if (sink.get_port_id() != pid) {
            continue;
          }
          for (const auto& driver : sink.get_driver_pins()) {
            drv = driver;  // first driver of that sink == the first matching edge
            break;
          }
          break;  // that `break` left the WHOLE walk
        }
        if (drv.is_invalid()) {
          continue;
        }
        bool ok = true;
        Val v = driver_val(drv, ok);
        if (ok) {
          emit_tap(d.name, v, static_cast<int>(d.bits), !sio->is_unsign(d.name));
        }
      }
      // OUTPUT ports: in a HIER walk the instance pin itself carries no value —
      // edges hop THROUGH boundaries to real leaves. Recover the internal
      // driver from any consumer: the consumer's own sink pin, the one that IS
      // this pin, resolves its driver DOWN into the callee, to the real
      // (memoized) leaf. An output nobody reads has no tap.
      auto same_pin = [](const hhds::Occurrence_pin& a, const hhds::Occurrence_pin& b) { return a == b; };
      for (const auto& d : sio->get_output_pin_decls()) {
        const auto pid = sio->get_output_port_id(d.name);
        bool ok = false;
        Val v;
        if (auto dp = node.get_driver_pin(pid); !dp.is_invalid()) {
          v = driver_val(dp, ok);  // flat/collapsed case: the pin value exists
        }
        if (!ok) {
          for (const auto& e : node.out_edges()) {
            if (e.driver.get_port_id() != pid || e.sink.is_invalid()) {
              continue;
            }
            auto consumer = e.sink.get_master_node();
            for (const auto& csink : consumer.inp_sorted_pins()) {
              if (!same_pin(csink, e.sink)) {
                continue;
              }
              for (const auto& driver : csink.get_driver_pins()) {
                v = driver_val(driver, ok);  // first driver of that sink == the first matching edge
                break;
              }
              break;  // that `break` left the WHOLE walk
            }
            if (ok) {
              break;
            }
          }
        }
        if (ok) {
          emit_tap(d.name, v, static_cast<int>(d.bits), !sio->is_unsign(d.name));
        }
      }
    }
  }

  // ---- M2 next-state functions. For each cut flop emit the value it latches
  // next cycle as a synthetic output keyed "<nxt><statekey>", so the miter
  // compares the two designs' next-state for every corresponding register (the
  // inductive step: equal current state + equal inputs => equal next state &
  // outputs). N = reset_active ? initial : (enable ? din : Q). reset_pin is a
  // shared primary input, so the same query covers the reset/base case.
  //
  // hier_sink_driver above uses occurrence edges rather than class-local pins,
  // which is required for a state endpoint inside an instance.
  // ---- CLOCK AWARENESS ----------------------------
  // This encoder never read `clock_pin` or `posclk`: the sink classifier
  // DISCARDED them, so the transition function was
  //     N = ITE(reset, initial, ITE(enable, din, Q))
  // and `lhd lec` FALSELY PROVED gated == ungated and two-clock == one-clock.
  //
  // SCOPE, and why it is this narrow. The BMC's reset prologue assumes ONE STEP
  // = ONE COMMIT; gate a commit on a real edge and a prologue step where the
  // clock does not toggle commits NOTHING, so a SYNC reset never lands. (Root
  // cause of ~40 false REFUTEDs on an earlier attempt: a one-flop design vs its
  // own round-trip, where the Pyrope side carries a reset_pin and the
  // round-tripped Verilog spells the same reset as `always @(posedge clock) if
  // (reset)`.) So gating is applied ONLY where that assumption is ALREADY
  // false — never to a plain flop on the design's single clock:
  //
  //   * an ICG clock cone `<clock-input> & <enables>`: it rises exactly on the
  //     reference rises where the enables are high, and one step IS one
  //     reference period, so it folds to "commit iff the enables are true". No
  //     edge detection, no prologue interaction. (Same fold sim uses.)
  //   * a design with TWO OR MORE distinct clock INPUT nets: "the one clock"
  //     does not exist, so each flop commits on a detected edge of its own net.
  //
  // A single-clock design gets NO gating term at all and encodes byte-for-byte
  // as before — which is what bounds the blast radius to the designs this is
  // meant to change.
  //
  // NOT closed by this: negedge-vs-posedge on the SAME clock. Distinguishing
  // those needs sub-cycle resolution (a rise phase then a fall phase, with the
  // negedge side reading post-rise values), i.e. the two-phase tick sim got in
  // M5. In a relational encoding that means encoding each step TWICE with the
  // posedge Qs re-seeded to their next-state — real work, and deliberately not
  // attempted here.
  // Distinct clock INPUT nets across this design's flops AND memories. A
  // memory's clock is a clock of the design like any flop's: counting flops
  // only left `memory on wr_clk + q on rd_clk` single-clock, so moving the
  // memory's write clock was PROVEN (design_clock_inputs counts the same set).
  absl::flat_hash_set<std::string> clk_inputs;
  for (const auto& fn : flops) {
    if (auto ci = flop_clock_input(fn)) {
      clk_inputs.insert(std::move(*ci));
    }
  }
  for (const auto& mc : mem_cuts) {
    if (!mc.clocks.comb) {
      for (const auto& [port, lane] : mc.clocks.lanes) {
        clk_inputs.insert(lane.name);
      }
    }
  }
  const bool multi_clock = clk_inputs.size() >= 2 || (force_multi_clock_ && !clk_inputs.empty());

  // Detected edge of clock input `name` whose CURRENT level is `cur`. The
  // previous level is ONE state per clock net, keyed "\x01clkprev:<name>" and
  // SHARED by every endpoint on that net -- flops, memories, gated domains --
  // and by both sides of the miter (clk_prev_): with a key per element kind
  // the solver could pick different previous levels for a memory and the
  // flops blasted out of it and refute equivalent designs. The next level is
  // emitted once (first writer wins unless `overwrite`, which keeps the flop
  // path's historical last-writer behaviour; the terms are equal anyway).
  auto clock_edge = [&](const std::string& name, const Val& cur, bool posedge, bool overwrite) -> Term {
    const Term cur_hot = tm_.mkTerm(Kind::DISTINCT, {cur.term, bv_const(tm_, cur.width, 0)});
    const std::string pkey = std::string("\x01clkprev:") + name;
    const std::string ckey = frame_tag(prefix) + pkey;
    auto pit = clk_prev_.find(ckey);
    if (pit == clk_prev_.end()) {
      pit = clk_prev_.emplace(ckey, seed_state(pkey, 1, false)).first;
    }
    const Term prev_hot = tm_.mkTerm(Kind::DISTINCT, {pit->second.term, bv_const(tm_, 1, 0)});
    const auto nkey = std::string("\x01nxt:") + pkey;
    if (overwrite || !out.outputs.contains(nkey)) {
      out.outputs[nkey] = Val{tm_.mkTerm(Kind::ITE, {cur_hot, bv_const(tm_, 1, 1), bv_const(tm_, 1, 0)}), 1, false};
    }
    return posedge ? tm_.mkTerm(Kind::AND, {tm_.mkTerm(Kind::NOT, {prev_hot}), cur_hot}) : tm_.mkTerm(Kind::AND, {prev_hot, tm_.mkTerm(Kind::NOT, {cur_hot})});
  };
  // CURRENT LEVEL of a resolved clock: its ONE bit of the input, never the
  // whole input (`clks != 0` would rise on either bit) and never the consumer's
  // own driver. Every endpoint keyed on `root.name()` -- flops, gates, memory
  // lanes -- then writes the SAME next-level term into the shared clkprev
  // state, whichever of them writes it first or last.
  auto clock_level = [&](const Clk_root<hhds::Occurrence_pin>& root, bool& lok) -> Val {
    Val v = driver_val(root.pin, lok);
    if (!lok || v.term.isNull()) {
      return v;
    }
    if (root.bit == 0 && v.width == 1) {
      return Val{v.term, 1, false};
    }
    if (root.bit >= v.width) {
      lok = false;
      return Val{};
    }
    return Val{bv_extract(tm_, v.term, root.bit, root.bit), 1, false};
  };

  for (size_t fi = 0; fi < flops.size(); ++fi) {
    const auto& node = flops[fi];
    const int depth = flop_depths[fi];
    auto qpin = node.get_driver_pin(0);
    int w = gu::real_width(qpin);
    if (w == 0) {
      w = 1;
    }
    bool sgn = !gu::is_unsign(qpin);
    const Val& qv = pin2val[qpin.get_occurrence_index()];  // Q (output stage) current-state, seeded above
    bool ok = true;

    // ---- PHASE SCHEDULE -------------------------------
    // Which microstep does this endpoint commit in, and is it THIS one? An
    // endpoint outside its batch simply HOLDS, which is how a later batch in the
    // same source period observes what an earlier one committed.
    const Phase_endpoint* pe = nullptr;
    bool commit_now = true;
    if (phased) {
      if (auto pit = phase_plan_->ep.find(box_node_key(node)); pit != phase_plan_->ep.end()) {
        pe = &pit->second;
      }
      const int my_ms = pe != nullptr ? static_cast<int>(pe->phase) : static_cast<int>(Phase::Rise);
      commit_now = single_step() || my_ms == microstep_ || (pe != nullptr && pe->data_latch);
    }
    // A CLOCK-ROLE latch's gate is TIMING, not data: the schedule already placed
    // it in the microstep where its window closes, so the gate must be ABSORBED
    // (commit unconditionally there, din = the transparent arm of tolg's hold
    // mux) and never AND-ed into the enable. AND-ing it evaluates the clock as a
    // free data input once per microstep -- measured as latch outputs stuck at
    // `x` under iverilog, and as a retyped flop with no clock at all.
    const bool absorb_gate = pe != nullptr && pe->clock_role_latch;

    // din: the value the FIRST stage latches each cycle (no enable/reset yet).
    bool has_din = false;
    Term din;
    Term din_xm;  // undef plane of din, fitted to w (null = fully known)
    hhds::Occurrence_pin din_pin = hier_sink_driver(node, "din");
    if (absorb_gate) {
      if (auto arm = transparent_arm(node); !arm.is_invalid()) {
        din_pin = arm;
      }
    }
    if (!din_pin.is_invalid()) {
      Val dv = driver_val(din_pin, ok);
      if (!ok) {
        return fail("flop '" + gu::debug_name(node) + "' din not encodable");
      }
      din = fit(dv, w);
      din_xm = fit_x_mask_to(tm_, dv, w);
      has_din = true;
    }

    // enable: a low write-enable holds the whole shift register (no din=q
    // feedback mux in the graph). const-false => the register never writes.
    bool enable_const_false = false;
    bool has_enable = false;
    Term en_hot;
    Term en_unknown;
    if (auto en_d = absorb_gate ? hhds::Occurrence_pin{} : hier_sink_driver(node, "enable"); !en_d.is_invalid()) {
      if (en_d.is_const() && !((undef_free || ref_undef_exact) && gu::const_of(en_d).has_unknowns())) {
        enable_const_false = gu::const_of(en_d).is_known_false();
      } else {
        Val ev = driver_val(en_d, ok);
        if (!ok) {
          return fail("flop '" + gu::debug_name(node) + "' enable not encodable");
        }
        en_hot = tm_.mkTerm(Kind::DISTINCT, {ev.term, bv_const(tm_, ev.width, 0)});
        has_enable = true;
        if (x_dontcare_ && !ev.x_mask.isNull()) {
          en_unknown = unknown_level(tm_, ev);
        }
      }
    }

    // reset: a non-const reset overrides every stage with the initial value when
    // asserted (cgen resets all stages identically).
    //
    // ASYNC vs SYNC matters ONLY under the phase schedule. At P == 1 one step is
    // one commit, so applying the reset outside the commit gate is exact for
    // both. At P == 4 it is not: a SYNC reset lands on the endpoint's own clock
    // edge, so applying it on all four microsteps resets a negedge flop three
    // microsteps early -- and against a front-end that spells the same reset
    // inside `din` (`if reset { r = init }`) that is a real, and spurious,
    // divergence. Measured on tests/equiv/flop_reset_matrix, whose six flops
    // cover the async/sync x posedge/negedge matrix.
    bool async_reset = false;
    if (auto a_d = hier_sink_driver(node, "async"); a_d.is_const()) {
      async_reset = !gu::const_of(a_d).is_known_false();
    }
    bool has_reset = false;
    Term rst_hot;
    Term rst_unknown;
    Term initv;
    Term initv_xm;  // undef plane of the reset value, fitted to w (null = fully known)
    // The reset is a LEVEL and `negreset` applies to a constant one too, as in cgen and the
    // simulator: a specialized active-low reset tied high (reset_pin=1, negreset=1) never fires,
    // and one tied low (reset_pin=0, negreset=1) is always asserted.
    const auto rst_d = hier_sink_driver(node, "reset_pin");
    bool negreset = false;
    if (auto neg_d = hier_sink_driver(node, "negreset"); neg_d.is_const()) {
      negreset = !gu::const_of(neg_d).is_known_false();
    }
    if (!rst_d.is_invalid() && (negreset || !rst_d.is_known_false())) {
      Val rv = driver_val(rst_d, ok);
      if (!ok) {
        return fail("flop '" + gu::debug_name(node) + "' reset not encodable");
      }
      Term rbit = tm_.mkTerm(Kind::DISTINCT, {rv.term, bv_const(tm_, rv.width, 0)});
      rst_hot = negreset ? tm_.mkTerm(Kind::NOT, {rbit}) : rbit;
      if (ref_undef_exact && !rv.x_mask.isNull()) {
        rst_unknown = unknown_level(tm_, rv);
      }
      initv = bv_const(tm_, w, 0);
      if (auto init_d = hier_sink_driver(node, "initial"); !init_d.is_invalid()) {
        Val iv = driver_val(init_d, ok);
        if (ok) {
          initv = fit(iv, w);
          initv_xm = fit_x_mask_to(tm_, iv, w);
        }
      }
      has_reset = true;
    }

    // Stage current-state values, din-side -> Q-side: [internals..., Q]. A
    // depth-1 flop is just [Q] (the original single-flop behavior). Each stage k
    // latches the previous stage's value (stage 0 latches din), gated by the
    // shared enable/reset.
    const std::vector<Val>& internals = flop_internals[fi];
    auto stage_cur = [&](int k) -> const Term& { return (k + 1 < depth) ? internals[static_cast<size_t>(k)].term : qv.term; };
    const std::string nm = flop_key(node.get_hier_name());
    // F7 source-map: resolve this flop's declaration to "file:line" once (the key
    // feeds every stage's \x01nxt: output and the downstream wit_state cuts). The
    // srcid rides tolg for a Pyrope node and the cgen ECMA-426 sourcemap for a
    // Verilog one; absent ⇒ no entry (the witness just renders the bare name).
    if (out.src_of_key.find(nm) == out.src_of_key.end()) {
      if (auto ref = node.base_node().attr(hhds::attrs::srcid); ref.has()) {
        auto span = g->source_locator().resolve_span(ref.get());
        if (!span.file.empty() && span.start_line.has_value()) {
          out.src_of_key[nm] = span.file + ":" + std::to_string(*span.start_line);
        }
      }
    }
    // Commit condition for the two shapes where "one step = one commit" is
    // already false (see the SCOPE note above). Null => commit every step, i.e.
    // exactly the previous behavior.
    Commit_level commit;
    const Term& commits = commit.on;
    // Set by a branch that fully MODELLED the clock even though it produced no
    // commit term (a Clock_cell with no enable is an identity buffer: it commits
    // every step, which is exactly a null `commits`). Without this the
    // fail-closed guard below could not tell "modelled, commits always" from
    // "could not model at all".
    bool clock_modelled = false;
    // With two or more unrelated clock roots the schedule owns LATCHES only (the
    // legacy path refuses the cell); every flop and memory keeps the encoder's
    // detected-edge model, which is the only thing that distinguishes their
    // clocks. See Phase_plan::multi_root.
    const bool plan_owns = phased && (!phase_plan_->multi_root() || gu::type_op_of(node) == Ntype_op::Latch);
    if (plan_owns) {
      // The SCHEDULE is the clock model. Everything the legacy branches below
      // derive per node -- gate folding, edge detection, the derived-clock
      // refusal -- was decided once, design-wide and hierarchy-aware, by
      // plan_phases(). Here it reduces to two facts: is this my microstep, and
      // is my clock gated.
      clock_modelled = true;
      if (!commit_now) {
        commit = {.on = tm_.mkBoolean(false)};
      } else if (pe != nullptr && !pe->guard_key.empty()) {
        if (pe->live_guard) {
          auto git = phase_plan_->guard_cones.find(pe->guard_key);
          if (git == phase_plan_->guard_cones.end()) {
            return fail_unsupported("latch '" + gu::debug_name(node) + "' has no encodable live enable cone");
          }
          for (const auto& cone : git->second) {
            bool ok2 = true;
            Val gv = driver_val(cone, ok2);
            if (!ok2 || gv.term.isNull()) {
              return fail_unsupported("latch '" + gu::debug_name(node) + "' has no encodable live enable cone");
            }
            commit.require(tm_, gate_level(tm_, gv));
          }
        } else if (single_step() || microstep_ == static_cast<int>(pe->guard_sample)) {
          // A consumer in the sampling microstep needs the value being sampled
          // now, not the previous period's guard state. P == 1 likewise reads
          // the live enable at its reference edge. The canonical chain keeps
          // every enable of a nested gate.
          commit = guard_term(pe->guard_key, ok);
          if (!ok) {
            return fail_unsupported("flop '" + gu::debug_name(node) + "' is clocked by a gate whose enable cone has no encodable driver");
          }
        } else {
          // The gate's guard was SAMPLED (see the guard-state emission after this
          // loop) on the inactive phase before the cell's own active edge; the
          // consumer reads that sample, never the live cone. Pinning the sample to
          // the consumer's own microstep reads an inverted cell's guard half a
          // period early -- a wrong verdict, not an UNKNOWN.
          commit = gate_level(tm_, seed_state(pe->guard_key, 1, false));
        }
      }
      if (commit_now && pe != nullptr && !pe->window_guard_key.empty()) {
        const auto live = guard_term(pe->window_guard_key, ok);
        if (!ok || live.on.isNull()) {
          return fail_unsupported("latch '" + gu::debug_name(node) + "' has no encodable data window qualifier");
        }
        commit.require(tm_, live);
      }
    } else if (auto clk_d = hier_sink_driver(node, "clock_pin"); !clk_d.is_invalid()) {
      // Dispatch on the clock's SHAPE, with pure width adjustment peeled off
      // (see peel_clock_width): a round-tripped `clk & en` reaches the flop as
      // get_mask(and(...)) and must still fold as the ICG it is.
      auto cn = peel_clock_width(clk_d).get_master_node();
      const auto cop = gu::type_op_of(cn);
      const auto clk_in = resolve_clk_input(clk_d);
      if (cop == Ntype_op::Clock_cell) {
        // The ONE recognized clock operator. The cell encodes the
        // glitch-free ICG CONTRACT: `en` is sampled AT clk_ref's active edge.
        // One encoder step IS that edge, so the commit condition is simply
        // "en held at this step" -- the same term the inline M8 fold produces,
        // now reachable when the gate was INSTANTIATED rather than spelled out.
        hhds::Occurrence_pin ref_d, en_d, optional_d, div_d, inv_d;
        for (const auto& sink : cn.inp_sorted_pins()) {
          const auto spid = static_cast<int>(sink.get_port_id());
          for (const auto& driver : sink.get_driver_pins()) {
            switch (spid) {
              case 2 : ref_d = driver; break;  // clk_ref
              case 3 : div_d = driver; break;  // div
              case 4 : en_d = driver; break;   // en
              case Ntype::clock_gate_optional_enable_pid: optional_d = driver; break;
              case 6 : inv_d = driver; break;  // invert
              default: break;
            }
          }
        }
        int divv = 1;
        if (div_d.is_const()) {
          const auto& dc = gu::const_of(div_d);
          divv = dc.is_just_i64() ? static_cast<int>(dc.to_just_i64()) : 0;
        }
        if (divv != 1) {
          // Deliberately NOT approximated. A divider's INITIAL PHASE has to be
          // part of its identity or two 180-degrees-apart div-by-2s compare
          // equal -- the clock-blindness false-PROVEN class.
          return fail_unsupported("flop '" + gu::debug_name(node) + "' is clocked by a Clock_cell with div=" + std::to_string(divv)
                                  + ", which is not implemented (v1 is div=1 only)");
        }
        if (inv_d.is_const() && !inv_d.is_known_false()) {
          // An inverted gate output commits on the OPPOSITE edge, which is a
          // negedge flop -- pass.single_edge's job (P=2), not something a
          // one-step-is-one-commit encoding can express.
          return fail_unsupported("flop '" + gu::debug_name(node)
                                  + "' is clocked by an INVERTED Clock_cell (the opposite edge); "
                                    "pass.single_edge must normalize it first");
        }
        if (resolve_clk_input(ref_d).is_invalid()) {
          return fail_unsupported("flop '" + gu::debug_name(node)
                                  + "' is clocked by a Clock_cell whose clk_ref is itself derived "
                                    "(gate of gate must be canonicalized to one cell first)");
        }
        clock_modelled = true;
        for (const auto& guard : {en_d, optional_d}) {
          if (guard.is_invalid()) {
            continue;
          }
          bool ok2 = true;
          Val gv = driver_val(guard, ok2);
          if (!ok2 || gv.term.isNull()) {
            return fail_unsupported("flop '" + gu::debug_name(node) + "' is clocked by a Clock_cell whose enable cone has no encodable driver");
          }
          commit.require(tm_, gate_level(tm_, gv));
        }
        // MULTI-CLOCK: "en held at this step" is relative to the REFERENCE
        // clock, which is only the whole story when one step IS one reference
        // period. With two or more clocks the cell's reference must also
        // RISE this step, or the gated flop commits on the other domain's edges.
        if (multi_clock) {
          const auto ref_in = resolve_clk_input(ref_d);
          bool rok = true;
          Val rv = clock_level(ref_in, rok);
          if (!rok || rv.term.isNull()) {
            return fail_unsupported("flop '" + gu::debug_name(node) + "' is clocked by a Clock_cell whose reference clock has no encodable driver");
          }
          commit.require(tm_, {.on = clock_edge(ref_in.name(), rv, true, false)});
        }
      } else if (cop == Ntype_op::And && clk_in.is_invalid()) {
        // ICG: `<clock-input> & <enables>` -> commit iff every non-clock
        // operand is true. Requires one operand to BE a clock input, or this is
        // some other derived clock and is left ungated (sound: unchanged).
        // EXACTLY ONE operand is the clock; the rest are enables. Both are
        // graph inputs in the canonical `clk & en`, so "is it an input?" cannot
        // tell them apart — that mistake classified `en` as a clock too, left
        // no guards, and silently produced no gating at all. Match by NAME
        // against the nets this design already uses as clocks, falling back to
        // the conventional spellings when (as in a pure-ICG design) no flop is
        // wired straight to a clock input. A miss just leaves the flop ungated,
        // i.e. the previous behavior — never a wrong verdict.
        // A clock that reaches EVERY flop through the gate never lands in
        // `clk_inputs` (that census walks flop clock_pins, and Get_mask wrappers
        // only -- an And stops it). Requiring membership therefore missed the
        // second-domain ICG entirely: `gclk = clk_b and gate` with another flop
        // on the default `clock` left `clk_inputs = {clock}`, neither operand
        // matched, and the flop was refused as an unmodellable derived clock.
        // Measured on tests/equiv/mclk_derived.
        //
        // So fall back to the conventional-spelling heuristic PER OPERAND. It is
        // the same disambiguator the empty-census case already used, and it is
        // deliberately narrow in both directions (`clk_b` matches; `gate`,
        // `clock_en`, `gclk_gate` do not -- Design_clocks::name_looks_like_clock).
        auto is_clock_operand = [&](const hhds::Occurrence_pin& d) {
          auto ci = resolve_clk_input(d);
          if (ci.is_invalid()) {
            return false;
          }
          const std::string input_name = ci.name();
          return clk_inputs.count(input_name) > 0 || livehd::latch_contract::Design_clocks::name_looks_like_clock(input_name);
        };
        // AMBIGUITY IS A REFUSAL, not a coin flip: if two operands both look
        // like clocks this is not an ICG (it is an AND of two clocks), and
        // picking the first would silently drop the other.
        // One driver == one of the old in-edges, so this stays a per-operand count.
        int n_clockish = 0;
        for (const auto& sink : cn.inp_sorted_pins()) {
          for (const auto& driver : sink.get_driver_pins()) {
            n_clockish += is_clock_operand(driver) ? 1 : 0;
          }
        }
        bool saw_clock = n_clockish != 1;         // !=1 -> never fold below
        Clk_root<hhds::Occurrence_pin> gate_ref;  // the gate's reference clock input (bit)
        Commit_level guards;
        bool gok = n_clockish == 1;
        for (const auto& sink : cn.inp_sorted_pins()) {
          for (const auto& driver : sink.get_driver_pins()) {
            if (gok && !saw_clock && is_clock_operand(driver)) {
              saw_clock = true;
              gate_ref = resolve_clk_input(driver);
              continue;
            }
            if (!gok) {
              break;
            }
            bool ok2 = true;
            Val gv = driver_val(driver, ok2);
            if (!ok2 || gv.term.isNull()) {
              gok = false;
              break;
            }
            guards.require(tm_, gate_level(tm_, gv));
          }
          if (!gok) {
            break;  // both of the old `break`s left the WHOLE walk, and both have gok==false
          }
        }
        if (gok && saw_clock && !guards.on.isNull()) {
          commit = guards;
          // SECOND-DOMAIN GATE. "commit iff the enables hold" is relative to the
          // REFERENCE clock, which is only the whole story when the gate hangs
          // off the design's one clock. If the gate's reference is a DIFFERENT
          // net from the flops' clock, the enable alone would let this flop
          // commit on the other domain's edges -- conflating two clocks, which
          // is exactly the false-PROVEN class the gated-vs-ungated guards exist
          // to stop. Combine it with a DETECTED EDGE of the gate's own
          // reference, the same model the multi-clock path uses, so the flop
          // commits only on clk_b's rise AND with the enable true.
          //
          // The same holds for a gate on ONE OF SEVERAL clocks the census did
          // count: in a multi-clock design no net is "the" reference, so the
          // enables alone would commit on every step whatever the gate's own
          // clock did. Both cases share the per-net previous level with the
          // flops and memories on that net (clock_edge).
          if (!gate_ref.is_invalid()) {
            const std::string rnm = gate_ref.name();
            if (multi_clock || (!clk_inputs.empty() && clk_inputs.count(rnm) == 0)) {
              bool rok = true;
              Val rv = clock_level(gate_ref, rok);
              if (!rok || rv.term.isNull()) {
                return fail_unsupported("flop '" + gu::debug_name(node) + "' is gated by a clock whose reference has no encodable driver");
              }
              commit.require(tm_, {.on = clock_edge(rnm, rv, true, false)});
            }
          }
        }
      } else if (multi_clock && !clk_in.is_invalid()) {
        // Two or more clock inputs: no net is "the" clock, soeach flop commits on
        // a detected edge of its own. The previous level is SHARED by both
        // sides of the miter (clk_prev_) — without that the solver simply picks
        // opposite initial levels and refutes equivalent designs.
        bool cok = true;
        Val cv = clock_level(clk_in, cok);
        if (cok && !cv.term.isNull()) {
          bool posedge = true;
          if (auto pc = hier_sink_driver(node, "posclk"); pc.is_const()) {
            posedge = !gu::const_of(pc).is_known_false();
          }
          commit = {.on = clock_edge(clk_in.name(), cv, posedge, true)};
        }
      }
      // ---- FAIL CLOSED on a clock this encoder does not model ---------------
      // Reaching here with `commits` still null and no resolvable clock INPUT
      // means the clock_pin is a DERIVED net that neither branch above could
      // handle: a divider (`div <= ~div`), a mux-selected clock, an inverted
      // clock, or an ICG cone whose clock operand could not be identified. The
      // old behaviour was to leave the flop UNGATED and encode it as committing
      // every step, with the derivation as dead code -- and the comment above
      // called that "never a wrong verdict". It is exactly a wrong verdict:
      // measured, `always @(posedge (clk ^ sel))` came back PROVEN equal to
      // `always @(posedge clk)`, a clock-divided flop PROVEN equal to an
      // undivided one, and `lhd formal verify` PROVED a property that is FALSE
      // in hardware. `lhd sim` has always refused this class outright
      // (`gated-clock-unsupported`); this is the same guard on the formal side.
      //
      // Latches and negedge flops do not reach this: pass.single_edge lowers
      // them away first, and it declines (loudly) what it cannot lower.
      if (commits.isNull() && !clock_modelled && resolve_clk_input(clk_d).is_invalid()) {
        return fail_unsupported("flop '" + gu::debug_name(node) + "' has a derived clock the encoder cannot model (driver op is "
                                + std::string(Ntype::get_name(gu::type_op_of(clk_d.get_master_node())))
                                + ", which is neither a clock input nor a foldable `<clock> & <enables>` gate); refusing "
                                  "rather than encode it as committing every step");
      }
    }

    const Term commit_unknown = x_dontcare_ ? commit.unknown(tm_) : Term{};
    for (int k = 0; k < depth; ++k) {
      const Term& self = stage_cur(k);
      Term source = (k == 0) ? (has_din ? din : self) : stage_cur(k - 1);
      Term nval = source;
      if (enable_const_false) {
        nval = self;  // never writes -> hold
      } else if (has_enable) {
        nval = tm_.mkTerm(Kind::ITE, {en_hot, source, self});
      }
      // A SYNC reset is part of the transition and belongs INSIDE the commit
      // gate; an ASYNC one overrides regardless of the clock and stays outside.
      // This applies both to scheduled microsteps and to explicit multi-clock
      // edges. With no commit predicate, a step is already one active edge.
      const bool sync_inside = has_reset && !async_reset && !commits.isNull();
      Term released = nval;  // the value the reset overrides
      if (sync_inside) {
        nval = tm_.mkTerm(Kind::ITE, {rst_hot, initv, nval});
      }
      // No commit this step => HOLD. Placed INSIDE the async reset ITE below so
      // an async reset still overrides, matching the shape this encoder had.
      const Term committed = nval;
      if (!commits.isNull()) {
        nval = tm_.mkTerm(Kind::ITE, {commits, nval, self});
      }
      if (has_reset && !sync_inside) {
        released = nval;
        nval = tm_.mkTerm(Kind::ITE, {rst_hot, initv, nval});
      }
      std::string key = (k + 1 < depth) ? (nm + "\x02p" + std::to_string(k)) : nm;
      Val nv{nval, w, sgn};
      Val shown;  // Encoded::async_resets
      if (has_reset && async_reset) {
        shown = Val{tm_.mkTerm(Kind::ITE, {rst_hot, initv, self}), w, sgn};
      }
      if (x_dontcare_) {
        // Mirror the next-state mux over the undef planes so a ?-fed flop's
        // next-state compare can be masked (the write path may carry X; the
        // hold path inherits the Q's plane; a reset override has the plane of
        // the reset value).
        Term self_u = (k + 1 < depth) ? fit_x_mask_to(tm_, internals[static_cast<size_t>(k)], w) : fit_x_mask_to(tm_, qv, w);
        Term src_u = (k == 0) ? (has_din ? din_xm : self_u) : fit_x_mask_to(tm_, internals[static_cast<size_t>(k - 1)], w);
        if (!self_u.isNull() || !src_u.isNull() || !en_unknown.isNull() || !initv_xm.isNull() || !rst_unknown.isNull() || !commit_unknown.isNull()) {
          auto zw = tm_.mkBitVector(static_cast<uint32_t>(w), 0);
          Term ru = initv_xm.isNull() ? zw : initv_xm;
          Term su = self_u.isNull() ? zw : self_u;
          Term du = src_u.isNull() ? zw : src_u;
          Term nu = du;
          if (enable_const_false) {
            nu = su;
          } else if (has_enable) {
            nu = tm_.mkTerm(Kind::ITE, {en_hot, du, su});
            // An unknown enable may select either the write or hold path.
            // Keep only bits known and equal on BOTH paths; choosing a free
            // power-on enable's value must not turn unwritten state into
            // known data and falsely refute a differently shaped netlist.
            if (!en_unknown.isNull()) {
              auto merged = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_OR, {du, su}), tm_.mkTerm(Kind::BITVECTOR_XOR, {source, self})});
              nu = tm_.mkTerm(Kind::ITE, {en_unknown, merged, nu});
            }
          }
          // Likewise an unknown reset: either its value or the one it overrides.
          auto reset_plane = [&](const Term& u, const Term& overridden) {
            const Term plane = tm_.mkTerm(Kind::ITE, {rst_hot, ru, u});
            if (rst_unknown.isNull()) {
              return plane;
            }
            const auto merged = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_OR, {ru, u}), tm_.mkTerm(Kind::BITVECTOR_XOR, {initv, overridden})});
            return tm_.mkTerm(Kind::ITE, {rst_unknown, merged, plane});
          };
          if (!shown.term.isNull()) {
            shown.x_mask = reset_plane(su, self);
          }
          if (sync_inside) {
            nu = reset_plane(nu, released);
          }
          if (!commits.isNull()) {
            const Term held = tm_.mkTerm(Kind::ITE, {commits, nu, su});
            if (commit_unknown.isNull()) {
              nu = held;
            } else {
              // As for an unknown enable: the new value or the held one.
              const Term merged
                  = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_OR, {nu, su}), tm_.mkTerm(Kind::BITVECTOR_XOR, {committed, self})});
              nu = tm_.mkTerm(Kind::ITE, {commit_unknown, merged, held});
            }
          }
          if (has_reset && !sync_inside) {
            nu = reset_plane(nu, released);
          }
          nv.x_mask = nu;
        }
      }
      out.outputs[std::string("\x01nxt:") + key] = nv;
      if (!shown.term.isNull()) {
        out.async_resets.insert_or_assign(key, Encoded::Async_reset{rst_hot, shown});
      }
      if (const char* dump_enc = livehd::debug::env<"LHD_LEC_DUMP_ENC">();
          dump_enc != nullptr && dump_enc[0] != '\0' && nm.find(dump_enc) != std::string::npos) {
        std::string ts = nval.toString();
        if (ts.size() > 4000) {
          ts.resize(4000);
          ts += "...<truncated>";
        }
        std::fprintf(stderr, "[LEC_ENC pfx=%s] nxt '%s' stage=%d/%d w=%d xmask=%d nval=%s\n", std::string(prefix).c_str(), key.c_str(), k, depth, w,
                     nv.x_mask.isNull() ? 0 : 1, ts.c_str());
      }
    }
  }

  // ---- SAMPLED CLOCK GUARDS ------------------------------------
  // A recognized clock gate is timing metadata, never an SMT data value and
  // never a scheduled endpoint. Its only effect is to gate the endpoints that
  // consume its output, through ONE guard sampled per source period on the
  // inactive phase immediately before the CELL's own active edge -- parity of
  // the cell, not of the consumer. A chain of gates canonicalizes to one guard
  // (`gate(gate(clk,en0),en1)` -> `en0 & en1`), which is why the plan carries a
  // cone LIST per key.
  //
  // The cut is always WRITTEN before it is READ inside a period (an ordinary
  // gate samples at microstep 0 and its consumers fire at 1 or 3; an inverted
  // one samples at 2 and its consumers fire at 3), so the power-on value is
  // unobservable and the two sides need not agree on it.
  if (phased && !single_step()) {
    // ONE pass over the endpoints instead of two nested scans per guard key
    // (the old shape was O(guard_cones * endpoints) twice over, on the design's
    // whole endpoint map). A key is a SAMPLED cut only when some endpoint reads
    // it that way; `live_guard` endpoints read their cone directly.
    absl::flat_hash_map<std::string, int> sampled_key_ms;
    for (const auto& [nk, pep] : phase_plan_->ep) {
      if (pep.guard_key.empty() || pep.live_guard) {
        continue;
      }
      // Every consumer of one cell shares the sample microstep, so the first
      // endpoint that names this key decides it.
      sampled_key_ms.try_emplace(pep.guard_key, static_cast<int>(pep.guard_sample));
    }
    for (const auto& [gkey, cones] : phase_plan_->guard_cones) {
      const auto sit = sampled_key_ms.find(gkey);
      if (sit == sampled_key_ms.end()) {
        continue;
      }
      // The plan is the WHOLE design's, but this encode may be one Sub def of
      // it (a mapped standard cell's model under an ICG-gated clock): a cone
      // rooted in another graph is not reachable from here, and the encode of
      // the graph that owns it samples it. Encoding it here failed the whole
      // def ("no encodable enable cone") and left the LEC undecided.
      if (std::any_of(cones.begin(), cones.end(), [&](const hhds::Occurrence_pin& c) { return c.get_occurrence_index().path.root_gid() != g->get_gid(); })) {
        continue;
      }
      const Val cur = seed_state(gkey, 1, false);
      const int sample_ms = sit->second;
      Term nxt = cur.term;
      Term nxt_x = cur.x_mask;
      if (sample_ms == microstep_) {
        Commit_level acc;
        bool gok = true;
        for (const auto& cone : cones) {
          bool ok2 = true;
          Val gv = driver_val(cone, ok2);
          if (!ok2 || gv.term.isNull()) {
            gok = false;
            break;
          }
          acc.require(tm_, gate_level(tm_, gv));
        }
        if (!gok || acc.on.isNull()) {
          return fail_unsupported("clock gate guard '" + gkey + "' has no encodable enable cone");
        }
        nxt = pred_to_bv(acc.on);
        nxt_x = acc.surely.isNull() ? Term{} : pred_to_bv(acc.unknown(tm_));
      }
      out.outputs[std::string("\x01nxt:") + gkey] = Val{nxt, 1, false, nxt_x};
    }
  }

  // ---- M4 memory cut, phase 2: now that write addr/din/enable are resolved,
  // build the next-state array and tie each fresh read dout to its real value.
  for (auto& mc : mem_cuts) {
    // BLACKBOXED (formal.ignore_memory): phase 1 already minted each read dout
    // as a SHARED free symbol across the two designs. Emit nothing else — no
    // dout tie, no next-state array, no read_all, no whole-array update — so
    // the memory contributes exactly one unconstrained shared value per (port,
    // cycle) and its CONTENTS are never compared. That is the whole meaning of
    // "excluded from formal": the reads still connect the two designs (so the
    // logic AROUND the memory is still proved), but nothing is claimed about
    // what the memory holds. Disclosed by the driver, like a trusted def.
    if (mc.ignored) {
      continue;
    }
    auto fit_unsigned = [&](const Val& v, int wd) -> Term { return fit_to(tm_, Val{v.term, v.width, false}, wd); };
    bool ok = true;

    // Scatter a size*bits bus into an array: entry i = bus[(i+1)*bits-1 : i*bits]
    // (entry 0 in the low bits), STOREd over `base`.
    auto array_from_bus = [&](const Term& base, const Term& bus) -> Term {
      Term arr = base;
      for (int i = 0; i < mc.sig.size; ++i) {
        Term slice = bv_extract(tm_, bus, (i + 1) * mc.sig.bits - 1, i * mc.sig.bits);
        arr = tm_.mkTerm(Kind::STORE, {arr, bv_const(tm_, mc.sig.addr_w, static_cast<uint64_t>(i)), slice});
      }
      return arr;
    };

    // The memory's COMMIT condition, when a recognized
    // Clock_cell gates its clock. Built once here (phase 2, where the
    // combinational fixpoint has run) and folded into ALL THREE places a memory
    // commits: the whole-array update, each per-port write mask, and the
    // sync-read register. Missing any one of them re-registers or re-writes on
    // a step the clock never ticked -- the "commits every step" mis-model this
    // whole guard exists to remove, just moved somewhere less obvious.
    //
    // The gate is a property of each CLOCK SINK (mc.commit_en), so with per-port
    // clocks every port commits on its OWN sink's enable. `mem_commit` is the
    // gate of sink 0 -- the one the whole array and the phase schedule
    // (sink_driver_hier "clock_pin") use; `gates_uniform` says every sink agrees.
    auto sink_en_pin = [&](size_t k) -> hhds::Occurrence_pin {
      auto it = mc.commit_en.find(k);
      return it == mc.commit_en.end() ? hhds::Occurrence_pin{} : it->second;
    };
    auto same_gate = [](const hhds::Occurrence_pin& a, const hhds::Occurrence_pin& b) { return a.is_invalid() ? b.is_invalid() : (!b.is_invalid() && a == b); };
    auto sink_of = [&](size_t pid) -> size_t { return mc.clocks.single ? 0 : pid; };
    std::map<size_t, Commit_level> sink_gate;  // only sinks with a non-identity Clock_cell
    for (const auto& [k, en] : mc.commit_en) {
      if (en.is_invalid()) {
        continue;
      }
      Val cv = driver_val(en, ok);
      if (!ok || cv.term.isNull()) {
        return fail_unsupported("memory '" + gu::debug_name(mc.node) + "' is clocked by a Clock_cell whose enable cone has no encodable driver");
      }
      sink_gate[k] = gate_level(tm_, cv);
    }
    auto gate_of_sink = [&](size_t k) -> Commit_level {
      auto it = sink_gate.find(k);
      return it == sink_gate.end() ? Commit_level{} : it->second;
    };
    bool gates_uniform = true;
    {
      const auto ref_pin = sink_en_pin(0);
      for (const auto& [k, lane] : mc.clocks.lanes) {
        gates_uniform = gates_uniform && same_gate(ref_pin, sink_en_pin(static_cast<size_t>(k)));
      }
      for (const auto& [k, en] : mc.commit_en) {
        gates_uniform = gates_uniform && same_gate(ref_pin, en);
      }
    }
    Commit_level mem_commit = gate_of_sink(0);
    // A port whose sink gate DIFFERS from sink 0's under the phase schedule:
    // the schedule's guard belongs to sink 0, so such a port takes only the
    // microstep gate (`phase_off`), never sink 0's guard.
    bool phase_off = false;
    bool phase_on = false;  // the phase schedule owns this memory's commit
    // PHASE SCHEDULE (M10): a memory is scheduled like any other endpoint. On a
    // microstep that is not its own it commits NOTHING -- the same three points
    // (whole-array update, per-port write mask, sync-read register) all hold --
    // which is what lets a rise-written array be READ by a fall-registered port
    // in the same source period.
    // A COMBINATIONAL memory (type==2: no clock at all) is PURE LOGIC and must be
    // evaluated on EVERY microstep -- it is a lookup table, not an endpoint. It
    // has no entry in the schedule (which enumerates CLOCKED endpoints only), so
    // without this guard it fell to the `Phase::Rise` default below and was
    // suppressed on the other three microsteps: its reads then served STALE data
    // to anything sampling at fall.
    //   Measured: a comb array feeding an output, in a design with any negedge
    // flop (which is what forces P>1), REFUTED against its own Verilog source --
    // `logic [3:0] rf_read [4]` + `assign o = rf_read[addr]`. It needs BOTH the
    // negedge endpoint (else single_step() and the gate never fires) and the
    // comb ARRAY (a scalar read is not a Memory cell and is never gated), which
    // is why it hid behind a register-file shape. See
    // lhd/tests/mem_partsel_write_test.sh.
    if (phased && !phase_plan_->multi_root() && !mc.is_comb) {
      phase_on = true;
      // The schedule saw ONLY sink 0's clock (one endpoint per memory). A port
      // on another root, or behind a DIFFERENT Clock_cell, has no guard or
      // microstep of its own here: refuse instead of letting it borrow sink 0's.
      if (!mc.clocks.single) {
        const Memory_clocks::Lane* ref_lane = nullptr;
        if (auto it = mc.clocks.lanes.find(0); it != mc.clocks.lanes.end()) {
          ref_lane = &it->second;
        } else if (!mc.clocks.lanes.empty()) {
          // Port 0 is unclocked (an async read port): the schedule placed the
          // memory on the design's single root (!multi_root() above), so the
          // clocked ports must agree with EACH OTHER. Comparing against a
          // missing lane 0 refused every port of minion's register file
          // (prim_rf_2r1w_preview `rf_q`), all of them on `clk_i`.
          ref_lane = &std::min_element(mc.clocks.lanes.begin(), mc.clocks.lanes.end(), [](const auto& a, const auto& b) { return a.first < b.first; })->second;
        }
        for (const auto& [k, lane] : mc.clocks.lanes) {
          if (ref_lane == nullptr || lane.name != ref_lane->name) {
            return fail_unsupported("memory '" + gu::debug_name(mc.node) + "' port " + std::to_string(k) + " runs on clock '"
                                    + lane.name
                                    + "', not the clock the formal phase schedule assigned to the memory; refusing "
                                      "rather than commit it on the wrong clock");
          }
          const auto en = sink_en_pin(static_cast<size_t>(k));
          if (!en.is_invalid() && !same_gate(en, sink_en_pin(0))) {
            return fail_unsupported("memory '" + gu::debug_name(mc.node) + "' port " + std::to_string(k)
                                    + " is clocked through a different Clock_cell than port 0; the formal phase "
                                      "schedule models one gate per memory");
          }
        }
      }
      const Phase_endpoint* mpe = nullptr;
      if (auto pit = phase_plan_->ep.find(box_node_key(mc.node)); pit != phase_plan_->ep.end()) {
        mpe = &pit->second;
      }
      const int my_ms = mpe != nullptr ? static_cast<int>(mpe->phase) : static_cast<int>(Phase::Rise);
      if (!single_step() && my_ms != microstep_) {
        phase_off = true;
        mem_commit = {.on = tm_.mkBoolean(false)};
      } else if (mpe != nullptr && !mpe->guard_key.empty()) {
        if (single_step()) {
          mem_commit = guard_term(mpe->guard_key, ok);
          if (!ok) {
            return fail_unsupported("memory '" + gu::debug_name(mc.node) + "' is clocked by a gate whose enable cone has no encodable driver");
          }
        } else {
          mem_commit = gate_level(tm_, seed_state(mpe->guard_key, 1, false));
        }
      }
    }

    // MULTI-CLOCK (see the flop path's CLOCK AWARENESS note): no net is "the"
    // clock, so every flop commits on a detected edge of its own clock -- and a
    // memory must too. It used to commit on EVERY step whatever its clock did:
    // a memory written on wr_clk was falsely REFUTED against its own mapped
    // netlist (whose blasted flops do commit on wr_clk's edge), and moving the
    // write to another clock was falsely PROVEN. The edge is folded into the
    // same commit points the Clock_cell gate uses: the whole-array update and
    // the sync reset take the memory's (single) clock, each write port and each
    // sync-read register its OWN port clock. With the formal phase schedule
    // owning endpoints (single root), the schedule is the clock model instead,
    // exactly as for flops.
    std::vector<Term> port_edge(mc.ports.size());  // per cell port; null = commits every step
    Term mem_edge;                                 // whole-array update / reset
    // A DEAD port clock (tied to a constant) never ticks, in EVERY clock model
    // -- not only the multi-clock one. The census (memory_clocks) leaves a
    // tied-off clock out of the clock count, so `posedge 1'b0` next to a
    // single live clock_a is a SINGLE-clock design (or, with a negedge flop, a
    // single-root phase schedule): the dead-port rule used to live only under
    // `multi_clock`, the port's edge stayed null and it committed on every
    // clk_a step (PROVEN against the same port on clk_a, REFUTED against no
    // port). See pass/lec/tests/lec_mem_dead_clock_test.sh.
    if (!mc.is_comb) {
      // Per-port clock edges: multi-clock, unless the phase schedule (single
      // root) owns the endpoints. Otherwise a live port keeps a null edge
      // (single clock: one step IS one period; phased: the schedule gates it).
      const bool lane_edges = multi_clock && !(phased && !phase_plan_->multi_root());
      if (lane_edges && mc.clocks.unresolved) {
        return fail_unsupported("memory '" + gu::debug_name(mc.node)
                                + "' is in a multi-clock design but its clock does not resolve to a clock input (or a "
                                  "Clock_cell on one); refusing rather than encode it as committing every step");
      }
      absl::flat_hash_map<std::string, Term> edge_by_name;
      auto edge_of = [&](const Memory_clocks::Lane& lane) -> Term {
        if (auto it = edge_by_name.find(lane.name); it != edge_by_name.end()) {
          return it->second;
        }
        bool cok = true;
        Val cv = clock_level(Clk_root<hhds::Occurrence_pin>{lane.pin, lane.bit}, cok);
        if (!cok || cv.term.isNull()) {
          return Term{};
        }
        // posedge: phase 1 already refused a falling-edge or mixed-edge memory
        // and an inverted Clock_cell, so every memory reaching here is rising.
        Term e = clock_edge(lane.name, cv, true, false);
        edge_by_name[lane.name] = e;
        return e;
      };
      const Memory_clocks::Lane* global = nullptr;  // the lane the whole array commits on
      bool mixed = false;
      for (const auto& [port, lane] : mc.clocks.lanes) {
        if (global == nullptr) {
          global = &lane;
        } else if (global->name != lane.name) {
          mixed = true;
        }
      }
      // A port's clock lane, or nullptr when it NEVER ticks. Own sink first
      // (per-port clocks); a port with no clock sink of its own takes the
      // memory's BASE clock -- the first port block carrying one, live or
      // tied off -- the rule cgen's memory wrapper applies; a constant there,
      // or no clock anywhere, never ticks (memory_clocks treats a tied-off
      // clock as idle, and the census leaves it out of the clock count).
      auto lane_of = [&](size_t pid) -> const Memory_clocks::Lane* {
        if (mc.clocks.single) {
          return global;
        }
        const int p = static_cast<int>(pid);
        if (auto it = mc.clocks.lanes.find(p); it != mc.clocks.lanes.end()) {
          return &it->second;
        }
        if (mc.clocks.tied_off.contains(p)) {
          return nullptr;
        }
        const auto lit = mc.clocks.lanes.begin();
        const auto tit = mc.clocks.tied_off.begin();
        if (lit != mc.clocks.lanes.end() && (tit == mc.clocks.tied_off.end() || lit->first < *tit)) {
          return &lit->second;
        }
        return nullptr;
      };
      // Does port `pid` never tick? Under per-port edges every port without a
      // lane is dead (unresolved lanes were refused above). Outside them a
      // port is dead only on POSITIVE evidence -- its own clock sink, or the
      // base sink it falls back to, is driven only by constants -- since a
      // live clock there need not resolve to an input (a single clock never
      // had to), and a memory with no clock sink at all keeps the old model.
      auto dead_of = [&](size_t pid) -> bool {
        if (lane_edges) {
          return lane_of(pid) == nullptr;
        }
        const auto& ck = mc.clocks;
        if (ck.single) {
          return ck.lanes.empty() && !ck.tied_off.empty() && !ck.unresolved;
        }
        const int p = static_cast<int>(pid);
        if (ck.lanes.contains(p)) {
          return false;
        }
        if (ck.tied_off.contains(p)) {
          return true;
        }
        if (ck.sinks.contains(p) || ck.sinks.empty()) {
          return false;  // a live (unresolved) clock of its own, or none anywhere
        }
        return ck.tied_off.contains(*ck.sinks.begin());
      };
      // An enable that is provably the constant 0 (every lane, no unknown bit).
      auto const_off = [&](const hhds::Occurrence_pin& en) -> bool {
        if (en.is_invalid()) {
          return false;  // no enable pin == always enabled
        }
        bool eok = true;
        Val ev = driver_val(en, eok);
        if (!eok || ev.term.isNull() || !ev.term.isBitVectorValue()) {
          return false;
        }
        if (!ev.x_mask.isNull() && (!ev.x_mask.isBitVectorValue() || ev.x_mask.getBitVectorValue(2).find('1') != std::string::npos)) {
          return false;
        }
        return ev.term.getBitVectorValue(2).find('1') == std::string::npos;
      };
      for (size_t pid = 0; pid < mc.ports.size(); ++pid) {
        if (dead_of(pid)) {
          // A DEAD port clock (tied to a constant, or -- under per-port edges
          // -- no clock at all): the port never commits. It used to be left
          // null here, and `with_edge` then fell back to the bare gate -- the
          // port committed on EVERY step, while the census (memory_clocks)
          // counts the same clock as never ticking. A write port that still
          // WRITES (a live enable), or a registered read port that still
          // reads, is a design whose dead clock is almost certainly a
          // front-end artifact: refuse rather than guess which clock the
          // author meant.
          const auto& p = mc.ports[pid];
          const bool writes = !p.rd && !p.din.is_invalid();
          const bool sreads = p.rd && mc.mtype == 1 && !p.addr.is_invalid();
          if ((writes || sreads) && !const_off(p.en)) {
            return fail_unsupported("memory '" + gu::debug_name(mc.node) + "' " + (writes ? "write" : "sync-read") + " port "
                                    + std::to_string(pid)
                                    + " is clocked by a CONSTANT (or has no clock), but its enable is live; a constant "
                                      "clock never ticks, so the port would never commit -- refusing rather than guess "
                                      "its clock");
          }
          port_edge[pid] = tm_.mkBoolean(false);
          continue;
        }
        if (!lane_edges) {
          continue;  // live port: the single clock / phase schedule commits it
        }
        const Memory_clocks::Lane* lane = lane_of(pid);
        port_edge[pid] = edge_of(*lane);
        if (port_edge[pid].isNull()) {
          return fail_unsupported("memory '" + gu::debug_name(mc.node) + "' port " + std::to_string(pid) + " clock '" + lane->name
                                  + "' has no encodable driver");
        }
      }
      if (lane_edges && global != nullptr && (mc.is_whole || !mc.reset.is_invalid())) {
        if (mixed) {
          return fail_unsupported("memory '" + gu::debug_name(mc.node)
                                  + "' has a whole-array update or reset but its ports run on DIFFERENT clocks; the "
                                    "encoder cannot tell which clock commits the whole array");
        }
        mem_edge = edge_of(*global);
        if (mem_edge.isNull()) {
          return fail_unsupported("memory '" + gu::debug_name(mc.node) + "' clock '" + global->name + "' has no encodable driver");
        }
      } else if (global == nullptr && !mc.clocks.unresolved && !mc.clocks.tied_off.empty() && (mc.is_whole || !mc.reset.is_invalid())) {
        // The memory's only clock is a constant: the whole array never commits
        // and a sync reset never lands (an async one still overrides). A live
        // bulk update is refused like a live port on a dead clock.
        if (mc.is_whole && !const_off(mc.update_enable)) {
          return fail_unsupported("memory '" + gu::debug_name(mc.node)
                                  + "' has a whole-array update clocked by a CONSTANT; a constant clock never ticks "
                                    "-- refusing rather than guess its clock");
        }
        mem_edge = tm_.mkBoolean(false);
      }
    }
    // The gate of cell port `pid`: its own clock sink's Clock_cell enable. Under
    // the phase schedule a port sharing sink 0's gate takes the schedule's
    // commit (`mem_commit`), an ungated port only the microstep gate.
    auto gate_of_port = [&](size_t pid) -> Commit_level {
      const size_t k = sink_of(pid);
      if (phase_on) {
        if (same_gate(sink_en_pin(k), sink_en_pin(0))) {
          return mem_commit;
        }
        return phase_off ? Commit_level{.on = tm_.mkBoolean(false)} : Commit_level{};
      }
      return gate_of_sink(k);
    };
    auto with_edge = [&](Commit_level gate, const Term& edge) -> Commit_level {
      gate.require(tm_, {.on = edge});
      return gate;
    };
    if (mc.is_whole && !gates_uniform) {
      return fail_unsupported("memory '" + gu::debug_name(mc.node)
                              + "' has a whole-array update but its port clocks are gated by DIFFERENT Clock_cells; "
                                "the encoder cannot tell which gate commits the whole array");
    }
    const auto whole_level = with_edge(mem_commit, mem_edge);
    const Term whole_commit = whole_level.on;

    // Whole-array bulk `update` is the BASE next-state (lowest priority); per-port
    // writes below STORE on top of it (per-port wins). update_enable gates the
    // whole array (hold = a_cur). A plain memory starts from a_cur unchanged.
    Term a_next = mc.a_cur;
    Mem_x_state x_next = mc.x_cur;
    if (mc.is_whole) {
      Val uv = driver_val(mc.update, ok);
      if (!ok) {
        return fail("memory '" + gu::debug_name(mc.node) + "' update bus not encodable");
      }
      // Fit the bus to the full size*bits width before the per-entry scatter: a
      // const-broadcast update (e.g. a reset/flush arm writing all-zeros) folds to
      // a NARROW const, and array_from_bus would then extract past its end. cgen
      // (wire [busw-1:0]) and cgen_sim (operand(.,W)) zero-extend the same way.
      Term upd_bus = fit_unsigned(uv, mc.sig.size * mc.sig.bits);
      Term a_upd = array_from_bus(mc.a_cur, upd_bus);
      // Mirror every arm applied below into `whole` so the cones consumer can
      // discharge this array cut with bit-vector obligations instead of the
      // array theory (Encoded::Mem_whole). An arm the encode SKIPS (a
      // non-encodable update_enable) makes the record inexact, which the
      // consumer reads as "keep the array cut" rather than as "unconditional".
      Encoded::Mem_whole whole;
      whole.bus = upd_bus;
      Commit_level when = whole_level;
      if (!mc.update_enable.is_invalid()) {
        Val ev = driver_val(mc.update_enable, ok);
        if (ok) {
          when.require(tm_, gate_level(tm_, ev));
          Term en_hot = tm_.mkTerm(Kind::DISTINCT, {ev.term, bv_const(tm_, ev.width, 0)});
          a_upd = tm_.mkTerm(Kind::ITE, {en_hot, a_upd, mc.a_cur});
          whole.cond = en_hot;
        } else {
          whole.exact = false;
        }
      }
      if (!whole_commit.isNull()) {
        a_upd = tm_.mkTerm(Kind::ITE, {whole_commit, a_upd, mc.a_cur});  // gated clock did not tick: HOLD
        whole.cond = whole.cond.isNull() ? whole_commit : tm_.mkTerm(Kind::AND, {whole.cond, whole_commit});
      }
      if (whole.cond.isNull()) {
        whole.cond = tm_.mkTrue();
      }
      // The hold arm of the record is `a_cur`, so the obligations it stands for
      // only imply equal next-states when BOTH designs hold the same a_cur.
      // build_shared_mems declines a memory with no out_edges or an ambiguous
      // shape bucket, and then each side minted its own free array symbol --
      // equal cond and equal bus would "prove" a pair whose hold behaviour was
      // never compared. Mark it inexact so the consumer keeps the array cut.
      if (!mc.a_cur_shared) {
        whole.exact = false;
      }
      out.mem_whole[mc.key] = whole;
      a_next = a_upd;
      if (mc.x_track) {
        // The unknown bits move with the update, as for a write port below: a known update of known contents needs no plane.
        const Term bus_x = plane_of(tm_, uv, mc.sig.size * mc.sig.bits);
        const Term maybe = when.unknown(tm_);
        if (!x_next.is_null() || !bus_x.isNull() || !maybe.isNull()) {
          const Mem_x_state held = x_next.is_null() ? mem_x_fresh(tm_, mc.sig, false, std::string(prefix) + mc.key + ":xep") : x_next;
          const Term known = bv_const(tm_, mc.sig.bits, 0);
          x_next = mem_x_restart(tm_, held, mc.sig, whole.cond, known, bus_x);
          if (!maybe.isNull()) {
            // Updated or not: a bit stays known where the old and the new contents are known and agree.
            Term old_bus, old_x;
            for (int i = 0; i < mc.sig.size; ++i) {
              const Term at = bv_const(tm_, mc.sig.addr_w, static_cast<uint64_t>(i));
              const Term word = tm_.mkTerm(Kind::SELECT, {mc.a_cur, at});
              const Term word_x = mem_x_read(tm_, held, at);
              old_bus = i == 0 ? word : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {word, old_bus});
              old_x = i == 0 ? word_x : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {word_x, old_x});
            }
            const Term either = or_planes(tm_, or_planes(tm_, old_x, bus_x), tm_.mkTerm(Kind::BITVECTOR_XOR, {old_bus, upd_bus}));
            x_next = mem_x_restart(tm_, x_next, mc.sig, maybe, known, either);
          }
        }
      }
    } else if (mc.is_comb && !mc.init.is_invalid()) {
      // type==2 combinational array / ROM: the base contents each cycle are the
      // comptime `init` constant, built PER-DESIGN (not the shared free symbol),
      // so a read with no covering write this cycle returns the initial value.
      // Soundness: pinning the SHARED symbol to each side's init would be unsound
      // when the two inits differ (contradictory assumptions -> vacuous proof);
      // building per-design and comparing OUTPUTS makes equal inits PROVE and
      // differing inits REFUTE. Per-port writes below override within the cycle;
      // reads see the post-write array (rd_src == a_next for is_comb). No next_mem.
      Val iv = driver_val(mc.init, ok);
      if (!ok) {
        return fail("memory '" + gu::debug_name(mc.node) + "' init contents not encodable");
      }
      a_next = array_from_bus(mc.a_cur, fit_unsigned(iv, mc.sig.size * mc.sig.bits));
    } else if (mc.is_rom) {
      // no-write PERSISTENT ROM (type==0/1): pin the per-design a_cur to the
      // comptime init constant so committed reads (rd_src == a_cur) return init.
      // a_cur is fresh per design here (not the shared symbol), so this is sound —
      // equal inits prove, differing inits refute via the compared outputs /
      // next-state. a_next stays a_cur (no writes) -> a constant next-state.
      Val iv = driver_val(mc.init, ok);
      if (!ok) {
        return fail("memory '" + gu::debug_name(mc.node) + "' init contents not encodable");
      }
      out.equalities.emplace_back(mc.a_cur, array_from_bus(mc.a_cur, fit_unsigned(iv, mc.sig.size * mc.sig.bits)));
    }
    // a_after[m] = the array after the first m APPLIED write ports (a_after[0]
    // == a_cur for a plain memory). `applied_upto[w]` maps a cell write-port
    // ordinal to its a_after index, since a port with no din is skipped by the
    // fold but still occupies a column of the `fwd` matrix.
    std::vector<Term> a_after;
    std::vector<Mem_x_state> x_after;
    std::vector<size_t> applied_upto;
    // Per cell write-port ordinal (lockstep with `applied_upto`): the resolved
    // (address, per-bit write mask) this port drives, for the `undef` X-plane
    // below. A null address = "this column writes nothing this cycle".
    std::vector<std::pair<Term, Term>> wr_am;
    // In induction, both arrays start equal. For a literal X write we can
    // choose the other mux arm and try to establish exact equality again.
    // Keep the original chain too. Forwarded reads would have to use the
    // same witness inside the step, so leave those to the ordinary miter.
    Term filled_next;
    const bool try_fill = x_dontcare_ && !memory_x_state_ && mc.a_cur_shared && !mc.is_comb && !mc.is_whole && (!mc.fwd || mc.fwd->is_known_false());
    a_after.emplace_back(a_next);
    x_after.emplace_back(x_next);
    for (size_t pid = 0; pid < mc.ports.size(); ++pid) {
      auto& p = mc.ports[pid];
      if (p.rd) {
        continue;
      }
      const auto port_level = with_edge(gate_of_port(pid), port_edge[pid]);
      const Term& port_commit = port_level.on;
      const Term port_unknown = mc.x_track ? port_level.unknown(tm_) : Term{};
      applied_upto.emplace_back(a_after.size() - 1);
      if (p.din.is_invalid()) {
        wr_am.emplace_back(Term{}, Term{});
        continue;
      }
      Val av = driver_val(p.addr, ok);
      Val dv = driver_val(p.din, ok);
      if (!ok) {
        return fail("memory '" + gu::debug_name(mc.node) + "' write addr/din not encodable");
      }
      Term addr = fit_unsigned(av, mc.sig.addr_w);
      // A narrowed signed din (e.g. an s5 Sum driving an s8 memory) sign-fills
      // the word, as cgen's `.wr_din_j(<signed wire>)` connection does and as
      // the X plane below is widened; forcing unsigned stores 0x10 for -16 and
      // lets a zero-extending implementation false-PROVE.
      Term din = fit_to(tm_, dv, mc.sig.bits);
      // Per-lane write mask: word-enable (wensize<=1) replicates the enable hot
      // bit across the whole word. Otherwise each of the `wensize` enable bits
      // controls one contiguous `bits/wensize` lane. This must expand every lane,
      // not treat an 8-lane byte/chunk mask as one whole-word boolean: cgen's
      // memory wrapper lowers each lane assignment to a separate write port, and
      // the two equivalent port decompositions only match under the real lane
      // semantics.
      Term wmask;
      Term enable_x;
      if (p.en.is_invalid()) {
        wmask = tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, mc.sig.bits, 0)});
      } else {
        Val ev = driver_val(p.en, ok);
        if (!ok) {
          return fail("memory '" + gu::debug_name(mc.node) + "' enable not encodable");
        }
        if (mc.x_track) {
          enable_x = ev.x_mask;
        }
        if (mc.wensize > 1 && mc.sig.bits % mc.wensize == 0) {
          const int lane_bits = mc.sig.bits / mc.wensize;
          // A narrowed signed mask (e.g. 0/-1) sign-fills the declared lanes;
          // forcing unsigned would enable only lane zero after bitwidth.
          const Term lanes = fit_to(tm_, ev, mc.wensize);
          Term mask;
          Term xmask;
          Term xlanes = fit_x_mask_to(tm_, ev, mc.wensize);
          for (int lane = mc.wensize - 1; lane >= 0; --lane) {
            const Term bit = bv_extract(tm_, lanes, lane, lane);
            const Term hot = tm_.mkTerm(Kind::DISTINCT, {bit, bv_const(tm_, 1, 0)});
            const Term lane_mask = tm_.mkTerm(Kind::ITE, {hot, tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, lane_bits, 0)}), bv_const(tm_, lane_bits, 0)});
            mask = mask.isNull() ? lane_mask : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {mask, lane_mask});
            if (!enable_x.isNull()) {
              auto xu = tm_.mkTerm(Kind::DISTINCT, {bv_extract(tm_, xlanes, lane, lane), bv_const(tm_, 1, 0)});
              auto xm = tm_.mkTerm(Kind::ITE, {xu, tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, lane_bits, 0)}), bv_const(tm_, lane_bits, 0)});
              xmask = xmask.isNull() ? xm : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {xmask, xm});
            }
          }
          wmask = mask;
          enable_x = xmask;
        } else {
          Term en_hot = tm_.mkTerm(Kind::DISTINCT, {ev.term, bv_const(tm_, ev.width, 0)});
          if (!enable_x.isNull()) {
            // As for a flop enable: a known-one bit makes the write certain.
            enable_x = tm_.mkTerm(Kind::ITE,
                                  {unknown_level(tm_, ev), tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, mc.sig.bits, 0)}), bv_const(tm_, mc.sig.bits, 0)});
          }
          wmask = tm_.mkTerm(Kind::ITE, {en_hot, tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, mc.sig.bits, 0)}), bv_const(tm_, mc.sig.bits, 0)});
        }
      }
      // Fold the commit into the MASK rather than into `a_next` alone: the
      // per-port record pushed into out.mem_wr below is an ALTERNATIVE proof
      // route (equal inputs => equal write chains, decided without the array
      // theory). Gating only the array term would leave the two routes
      // disagreeing about whether this step wrote at all.
      if (!port_commit.isNull()) {
        const Term none = bv_const(tm_, mc.sig.bits, 0);
        if (!enable_x.isNull() || !port_unknown.isNull()) {
          const Term lanes_x = enable_x.isNull() ? none : tm_.mkTerm(Kind::ITE, {port_commit, enable_x, none});
          // The clock may tick or not: every enabled lane may be written.
          enable_x = port_unknown.isNull()
                         ? lanes_x
                         : tm_.mkTerm(Kind::ITE, {port_unknown, enable_x.isNull() ? wmask : tm_.mkTerm(Kind::BITVECTOR_OR, {wmask, enable_x}), lanes_x});
        }
        wmask = tm_.mkTerm(Kind::ITE, {port_commit, wmask, none});
      }
      // Record AFTER the commit gate so the X-plane inherits the enable, the
      // per-bit wensize mask and the gated clock for free.
      wr_am.emplace_back(addr, wmask);
      auto store = [&](const Term& array, const Term& word) {
        const auto old = tm_.mkTerm(Kind::SELECT, {array, addr});
        const auto keep = tm_.mkTerm(Kind::BITVECTOR_AND, {tm_.mkTerm(Kind::BITVECTOR_NOT, {wmask}), old});
        const auto set = tm_.mkTerm(Kind::BITVECTOR_AND, {wmask, word});
        return tm_.mkTerm(Kind::STORE, {array, addr, tm_.mkTerm(Kind::BITVECTOR_OR, {keep, set})});
      };
      if (try_fill) {
        const auto word = memory_fill_witness(p.din, dv, din, mc.sig.bits);
        if (!filled_next.isNull() || word != din) {
          filled_next = store(filled_next.isNull() ? a_next : filled_next, word);
        }
      }
      auto data_x = mc.x_track ? fit_x_mask_to(tm_, dv, mc.sig.bits) : Term{};
      // A known write into an all-known memory keeps it all-known: the plane
      // is materialized only once some unknown can actually be stored.
      if (mc.x_track && x_next.is_null() && (!data_x.isNull() || !enable_x.isNull() || !av.x_mask.isNull())) {
        x_next = mem_x_fresh(tm_, mc.sig, false, std::string(prefix) + mc.key + ":xep");
      }
      if (mc.x_track && !x_next.is_null()) {
        auto zero = bv_const(tm_, mc.sig.bits, 0);
        auto old_x = mem_x_read(tm_, x_next, addr);
        if (data_x.isNull()) {
          data_x = zero;
        }
        auto next_x = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_AND, {tm_.mkTerm(Kind::BITVECTOR_NOT, {wmask}), old_x}),
                                                      tm_.mkTerm(Kind::BITVECTOR_AND, {wmask, data_x})});
        if (!enable_x.isNull()) {
          const auto old = tm_.mkTerm(Kind::SELECT, {a_next, addr});
          auto either = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_OR, {old_x, data_x}), tm_.mkTerm(Kind::BITVECTOR_XOR, {old, din})});
          next_x = tm_.mkTerm(Kind::BITVECTOR_OR, {next_x, tm_.mkTerm(Kind::BITVECTOR_AND, {enable_x, either})});
        }
        x_next = mem_x_write(tm_, x_next, addr, next_x);
        if (!av.x_mask.isNull()) {
          // An unknown write address may touch any entry. Conservatively cloud
          // the array on a possible write; later known writes restore knowledge.
          auto possible = enable_x.isNull() ? wmask : tm_.mkTerm(Kind::BITVECTOR_OR, {wmask, enable_x});
          auto uncertain
              = tm_.mkTerm(Kind::AND, {tm_.mkTerm(Kind::DISTINCT, {av.x_mask, bv_const(tm_, av.width, 0)}), tm_.mkTerm(Kind::DISTINCT, {possible, zero})});
          x_next = mem_x_restart(tm_, x_next, mc.sig, uncertain, tm_.mkTerm(Kind::BITVECTOR_NOT, {zero}));
        }
      }
      a_next = store(a_next, din);
      // Snapshot after each write port so a read port can source the array as
      // of its own program position: `fwd` row r is a PREFIX of the write ports
      // under ordering="program" (and all/none under "fwd"/"none"), so
      // a_after[m] is exactly what read port r with m forwarded writes sees.
      a_after.emplace_back(a_next);
      x_after.emplace_back(x_next);
      // The bit-vector inputs this port contributes to the chain: equal inputs on
      // both sides => equal chains, provable without the array theory.
      out.mem_wr[mc.key].push_back(Encoded::Mem_wr_port{addr, wmask, din});
    }

    // Reset (highest priority) tops the next-state of ANY persistent memory
    // with a `reset` condition — the whole-array `update` cell and the per-port
    // `reg m:[N]T = <const>` alike: a_next = reset ? <init bus array> : a_next.
    // The init bus may be runtime (e.g. enqPtrVec resets to a computed wire), or
    // absent (=> zero). A per-port memory gets a Mem_whole record with a NULL
    // bus so the cones consumer compares the reset arm (or keeps the array cut)
    // instead of trusting the per-port route alone: equal write ports do NOT
    // imply equal next-state when the reset values differ.
    if (!mc.is_comb && !mc.reset.is_invalid()) {
      Val rv = driver_val(mc.reset, ok);
      if (ok) {
        Term rst_hot = tm_.mkTerm(Kind::DISTINCT, {rv.term, bv_const(tm_, rv.width, 0)});
        // A SYNC reset is part of the transition: in a multi-clock design it
        // lands only on the memory clock's edge, like a flop's sync reset
        // inside its commit gate. An ASYNC one (memory_async_reset) overrides
        // regardless of the clock.
        const auto async_attr = mc.node.base_node().attr(livehd::attrs::memory_async_reset);
        if (!mem_edge.isNull() && !(async_attr.has() && async_attr.get() != 0)) {
          rst_hot = tm_.mkTerm(Kind::AND, {mem_edge, rst_hot});
        }
        Term init_bus;
        if (!mc.init.is_invalid()) {
          Val iv = driver_val(mc.init, ok);
          // Same widening the update arm needs: an all-zeros / broadcast reset
          // value folds to a NARROW const, and array_from_bus would then
          // bv_extract past its end (which throws, aborting the run).
          init_bus = ok ? fit_unsigned(iv, mc.sig.size * mc.sig.bits) : bv_const(tm_, mc.sig.size * mc.sig.bits, 0);
        } else {
          init_bus = bv_const(tm_, mc.sig.size * mc.sig.bits, 0);
        }
        if (mc.x_track) {
          Term init_xm;
          if (!mc.init.is_invalid()) {
            auto iv = driver_val(mc.init, ok);
            init_xm = fit_x_mask_to(tm_, iv, mc.sig.size * mc.sig.bits);
          }
          // Resetting to fully known contents needs a plane only if one exists.
          if (!x_next.is_null() || !init_xm.isNull()) {
            if (x_next.is_null()) {
              x_next = mem_x_fresh(tm_, mc.sig, false, std::string(prefix) + mc.key + ":xep");
            }
            x_next = mem_x_restart(tm_, x_next, mc.sig, rst_hot, bv_const(tm_, mc.sig.bits, 0), init_xm);
          }
        }
        Term a_init = array_from_bus(mc.a_cur, init_bus);
        a_next = tm_.mkTerm(Kind::ITE, {rst_hot, a_init, a_next});
        if (!filled_next.isNull()) {
          filled_next = tm_.mkTerm(Kind::ITE, {rst_hot, a_init, filled_next});
        }
        auto& rec = out.mem_whole[mc.key];
        rec.reset = rst_hot;
        rec.init = init_bus;  // raw, as fed to array_from_bus; the consumer sort-checks
        if (!mc.a_cur_shared) {
          rec.exact = false;  // same rule as the update record: the hold arm is a per-design free array
        }
      } else {
        out.mem_whole[mc.key].exact = false;  // a reset arm we could not model tops the next-state
      }
    }

    // Tie each fresh read dout to select(read-source, addr). A combinational
    // whole-array reads its POST-update contents (a_next == the live array); a
    // registered whole-array and plain memory read committed state (a_cur, since
    // fwd is forced 0 for whole-arrays); fwd!=0 plain memories forward writes.
    applied_upto.emplace_back(a_after.size() - 1);  // sentinel: "all write ports"
    const size_t n_wr = applied_upto.empty() ? 0 : applied_upto.size() - 1;
    // `fwd` is a per-(read,write) MATRIX (graph/cell.cpp): bit (r*n_wr + w) =>
    // read port r sees write port w's new data. ordering="program" makes each
    // row a PREFIX of the write ports, so read r simply sources the array as of
    // its own program position (a_after[...]); "fwd" is the full row and "none"
    // an empty one. A legacy hand-written non-prefix mask cannot be expressed
    // as a snapshot, so it keeps the historical coarse behavior (any bit set =>
    // read the fully-written array).
    auto fwd_bit = [&](size_t r, size_t w) { return mc.fwd && mc.fwd->bit_test(static_cast<int>(r * n_wr + w)); };
    // The snapshot read port r sees: the committed state, the fully written
    // one, or the one after its forwarded prefix -- for the array and for its
    // knowledge state alike.
    auto rd_snapshot = [&](size_t r, const auto& cur, const auto& next, const auto& after) -> const auto& {
      if (mc.is_comb) {
        // A clockless array resolves in program order over its base contents
        // (a_after[0]: the `update` bus or the power-on contents): row r is
        // the prefix of write ports that precede read r.
        if (n_wr == 0 || !mc.fwd) {
          return next;  // no matrix: every write is seen
        }
        size_t seen = 0;
        while (seen < n_wr && fwd_bit(r, seen)) {
          ++seen;
        }
        for (size_t w = seen; w < n_wr; ++w) {
          if (fwd_bit(r, w)) {
            return next;  // not a prefix: the coarse (fully written) read
          }
        }
        return after[applied_upto[seen]];
      }
      if (mc.is_whole || n_wr == 0) {
        return (mc.fwd && !mc.fwd->is_known_false()) ? next : cur;
      }
      size_t forwarded_writes = 0;
      while (forwarded_writes < n_wr && fwd_bit(r, forwarded_writes)) {
        ++forwarded_writes;
      }
      // Scan for a set bit BEYOND the prefix FIRST: a row with a hole (e.g.
      // 0b10 from a legacy `fwd=2` or an explicit __memory matrix) is not
      // expressible as a snapshot. Falling through to `a_cur` here would both
      // UNDER-forward and — because `rd_src == a_cur` sets `shared_cur` — let
      // the two designs' douts be assumed equal on equal addresses, which is a
      // false PROVEN. Over-forwarding (a_next) is the safe direction.
      for (size_t w = forwarded_writes; w < n_wr; ++w) {
        if (fwd_bit(r, w)) {
          return next;  // historical coarse behavior
        }
      }
      if (forwarded_writes == 0) {
        return cur;
      }
      return after[applied_upto[forwarded_writes]];
    };
    auto rd_source = [&](size_t r) -> const Term& { return rd_snapshot(r, mc.a_cur, a_next, a_after); };
    auto x_source = [&](size_t r) -> const Mem_x_state& { return rd_snapshot(r, mc.x_cur, x_next, x_after); };
    // Read port k's ordering="none" collision bits at `addr`, and the bits a
    // write column already decided (`claimed`). Walk the write columns HIGH ->
    // LOW, the priority gen_mem_wrapper's ITE chain gives the emitted RTL: the
    // first rung that HITS decides the bit, and a plain (neither fwd nor
    // undef) column emits no rung, so it does not stop the chain. Bits an
    // upper FWD column forwards are DEFINED -- they read that column's din --
    // so a lower undef column must not cloud them. ORing every undef column
    // unconditionally masked those bits too and let a real difference inside
    // the window pass as PROVEN.
    auto collision = [&](size_t k, const Term& addr) -> std::pair<Term, Term> {
      Term zero = bv_const(tm_, mc.sig.bits, 0);
      Term undef = zero;
      Term claimed = zero;
      for (size_t wi = std::min(n_wr, wr_am.size()); wi-- > 0;) {
        const bool u = mc.undef && mc.undef->bit_test(static_cast<int>(k * n_wr + wi));
        if (!u && !fwd_bit(k, wi)) {
          continue;
        }
        if (wr_am[wi].first.isNull()) {
          continue;  // no din this cycle: the column writes nothing and claims nothing
        }
        Term hit = tm_.mkTerm(Kind::EQUAL, {wr_am[wi].first, addr});
        Term rung = tm_.mkTerm(Kind::ITE, {hit, wr_am[wi].second, zero});
        if (u) {
          // UNDEF is emitted BEFORE FWD inside one write port's step, so it
          // wins a pair that sets both (upass_tolg rejects that spelling; a
          // matrix built elsewhere still lands on the wrapper's answer).
          undef = tm_.mkTerm(Kind::BITVECTOR_OR, {undef, tm_.mkTerm(Kind::BITVECTOR_AND, {rung, tm_.mkTerm(Kind::BITVECTOR_NOT, {claimed})})});
        }
        claimed = tm_.mkTerm(Kind::BITVECTOR_OR, {claimed, rung});
      }
      return {undef, claimed};
    };
    for (size_t k = 0; k < mc.rd_fresh.size(); ++k) {
      const Term& rd_src = rd_source(k);
      Val av = driver_val(mc.rd_addr[k], ok);
      if (!ok) {
        return fail("memory '" + gu::debug_name(mc.node) + "' read addr not encodable");
      }
      Term addr = fit_unsigned(av, mc.sig.addr_w);
      Term real = tm_.mkTerm(Kind::SELECT, {rd_src, addr});
      // The implementation's undefined read: the colliding bits take the free
      // value minted in phase 1, every other bit the stored word.
      const bool free_undef = k < mc.rd_xfree.size() && !mc.rd_xfree[k].isNull();
      if (free_undef) {
        const Term undef = collision(k, addr).first;
        real = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_AND, {real, tm_.mkTerm(Kind::BITVECTOR_NOT, {undef})}),
                                               tm_.mkTerm(Kind::BITVECTOR_AND, {mc.rd_xfree[k], undef})});
      }
      // ordering="none": tie the deferred X bit-plane minted in phase 1 to this
      // read's collision predicate. The plane is the OR of every undefined write
      // column's write mask, gated on that column hitting THIS read address —
      // so it is bit-exact (a per-bit wensize write only clouds the bits it
      // writes) and empty on every non-colliding cycle. The VALUE above is
      // untouched: `rd_src` stays a_cur, so the `shared_cur` dout-merge route
      // keeps working and no false PROVEN is introduced.
      if (k < mc.rd_xmask.size() && !mc.rd_xmask[k].isNull()) {
        Term zero = bv_const(tm_, mc.sig.bits, 0);
        Term plane = zero;
        // A null knowledge array (none yet, or a snapshot taken before the
        // first unknown write this cycle) is the all-known plane.
        if (mc.x_track) {
          if (const Mem_x_state& x_src = x_source(k); !x_src.is_null()) {
            plane = mem_x_read(tm_, x_src, addr);
          }
        }
        if (!av.x_mask.isNull()) {
          auto unknown = tm_.mkTerm(Kind::DISTINCT, {av.x_mask, bv_const(tm_, av.width, 0)});
          plane = tm_.mkTerm(Kind::ITE, {unknown, tm_.mkTerm(Kind::BITVECTOR_NOT, {zero}), plane});
        }
        // The collision bits; `claimed` = bits a write column already resolved.
        const auto [undef, claimed] = collision(k, addr);
        plane = tm_.mkTerm(Kind::BITVECTOR_OR, {plane, undef});
        if (!mc.rd_enable[k].is_invalid()) {
          Val ev = driver_val(mc.rd_enable[k], ok);
          if (!ok) {
            return fail("memory read enable not encodable");
          }
          // Off, or not known to be on.
          Term disabled = tm_.mkTerm(Kind::EQUAL, {never_unknown(ev.x_mask) ? ev.term : known_ones(tm_, ev), bv_const(tm_, ev.width, 0)});
          Term base_x = tm_.mkTerm(Kind::ITE, {disabled, tm_.mkTerm(Kind::BITVECTOR_NOT, {claimed}), zero});
          plane = tm_.mkTerm(Kind::BITVECTOR_OR, {plane, base_x});
        }
        if (static_cast<uint64_t>(mc.sig.size) < (uint64_t{1} << mc.sig.addr_w)) {
          Term outside = tm_.mkTerm(Kind::BITVECTOR_UGE, {addr, bv_const(tm_, mc.sig.addr_w, static_cast<uint64_t>(mc.sig.size))});
          plane = tm_.mkTerm(Kind::ITE, {outside, tm_.mkTerm(Kind::BITVECTOR_NOT, {zero}), plane});
        }
        out.equalities.emplace_back(mc.rd_xmask[k], plane);
      }
      // A dout that reads the SHARED committed contents is a candidate for
      // merging with the other design's matching port: equal address + the same
      // array term => provably equal values. A forwarding / combinational read
      // sources this design's OWN a_next, so nothing can be assumed about it.
      const bool shared_cur = !mc.is_comb && !mc.is_rom && rd_src == mc.a_cur;
      if (!free_undef) {
        // An undefined implementation read is not a function of (array,
        // address): exporting it would let the merge and exact-read routes
        // replace its free bits with the stored word.
        out.mem_rd[mc.key].push_back(Encoded::Mem_rd_port{mc.rd_fresh[k], addr, mc.mtype == 1 ? Term{} : real, shared_cur});
      }
      if (mc.mtype == 1 && shared_reads != nullptr) {
        // Sync read (latency-1): rd_fresh is the CURRENT registered dout (seeded
        // from shared_reads in phase 1); THIS cycle's read is its NEXT state,
        // threaded forward by the caller like next_mem. The dout thus lands one
        // cycle after the address. (Gated on shared_reads so callers that do not
        // thread it keep the latency-0 tie below — a sound conservative default.)
        //
        // The dout REGISTER is clocked by the same (possibly gated) clock, so a
        // step the gate suppressed must HOLD it. This is the third commit point
        // and the easiest to miss: writes look correctly gated while the read
        // port quietly re-registers every step.
        const auto rd_level = k < mc.rd_pid.size() ? with_edge(gate_of_port(mc.rd_pid[k]), port_edge[mc.rd_pid[k]]) : mem_commit;
        const Term& rd_commit = rd_level.on;
        Val nv{rd_commit.isNull() ? real : tm_.mkTerm(Kind::ITE, {rd_commit, real, mc.rd_fresh[k]}), mc.sig.bits, false};
        // ordering="none": the dout REGISTER captures this cycle's X plane along
        // with the value, so a gate-suppressed step must hold BOTH — otherwise
        // the plane would appear a cycle early or vanish. `is_signed` stays false:
        // the consumer only re-seeds this map and phase 1 re-derives the sign
        // from the dout pin.
        Term read_x = k < mc.rd_xmask.size() ? mc.rd_xmask[k] : Term{};
        Term held_x = k < mc.rd_xcur.size() ? mc.rd_xcur[k] : Term{};
        const Term rd_unknown = x_dontcare_ ? rd_level.unknown(tm_) : Term{};
        if (!read_x.isNull() || !held_x.isNull() || !rd_unknown.isNull()) {
          if (read_x.isNull()) {
            read_x = bv_const(tm_, mc.sig.bits, 0);
          }
          if (held_x.isNull()) {
            held_x = bv_const(tm_, mc.sig.bits, 0);
          }
          nv.x_mask = rd_commit.isNull() ? read_x : tm_.mkTerm(Kind::ITE, {rd_commit, read_x, held_x});
          if (!rd_unknown.isNull()) {
            const Term either
                = tm_.mkTerm(Kind::BITVECTOR_OR, {tm_.mkTerm(Kind::BITVECTOR_OR, {read_x, held_x}), tm_.mkTerm(Kind::BITVECTOR_XOR, {real, mc.rd_fresh[k]})});
            nv.x_mask = tm_.mkTerm(Kind::ITE, {rd_unknown, either, nv.x_mask});
          }
        }
        out.next_read[mc.rd_key[k]] = nv;
      } else {
        out.equalities.emplace_back(mc.rd_fresh[k], real);
      }
    }
    // Combinational read_all: tie its deferred symbol to CONCAT(SELECT(a_next,i))
    // — a comb array reads its POST-update contents (rd_source() returns a_next
    // for is_comb).
    if (mc.is_comb && !mc.ra_fresh.isNull()) {
      Term bus = tm_.mkTerm(Kind::SELECT, {a_next, bv_const(tm_, mc.sig.addr_w, 0)});
      for (int i = 1; i < mc.sig.size; ++i) {
        Term ei = tm_.mkTerm(Kind::SELECT, {a_next, bv_const(tm_, mc.sig.addr_w, static_cast<uint64_t>(i))});
        bus = tm_.mkTerm(Kind::BITVECTOR_CONCAT, {ei, bus});
      }
      out.equalities.emplace_back(mc.ra_fresh, bus);
      if (!mc.ra_xmask.isNull()) {
        Term plane;
        for (int i = 0; i < mc.sig.size; ++i) {
          Term ei = x_next.is_null() ? bv_const(tm_, mc.sig.bits, 0) : mem_x_read(tm_, x_next, bv_const(tm_, mc.sig.addr_w, static_cast<uint64_t>(i)));
          plane = plane.isNull() ? ei : tm_.mkTerm(Kind::BITVECTOR_CONCAT, {ei, plane});
        }
        out.equalities.emplace_back(mc.ra_xmask, plane);
      }
    }

    // A combinational whole-array has no persistent state -> no next_mem (its
    // contents are a pure function of this cycle's update, compared as outputs).
    if (!mc.is_comb) {
      out.next_mem[mc.key] = a_next;
      out.cur_mem[mc.key] = mc.a_cur;
      if (!filled_next.isNull()) {
        out.filled_next_mem[mc.key] = filled_next;
      }
      if (!x_next.is_null()) {
        out.next_mem_x[mc.key] = x_next;
      }
    }
  }

  // ---- Outputs: value driving each output sink, fit to the declared width.
  // Read through the HIER resolver, not the class edges: an output driven
  // DIRECTLY by a descended sub-instance's output pin (the pass.partition /
  // pass.abc wrapper shape: `out <- __flat___top__c0.f_o`, an anonymous region
  // wrapper's output pin with no comb node between)
  // has no pin2val entry for the boundary pin itself — the encoded producer
  // lives inside the child body and is keyed by ITS hier frame. A hier-context
  // handle's get_driver_pins() resolves the output sink to the real leaf drivers
  // (and stops at an opaque collapsed boundary, whose box outputs ARE keyed on
  // the boundary pin — the occurrence view's owned policy covers this walk too).
  // PLURAL and then front(): same list the retired inp_edges() built, same order.
  auto output_view = g->occurrences(opaque);
  absl::flat_hash_map<uint32_t, std::string_view> output_names;  // by port id, for the first release pair
  for (const auto& d : gio->get_output_pin_decls()) {
    auto spin = g->get_output_pin(d.name);
    if (spin.is_invalid()) {
      continue;
    }
    if (unobserved_outputs_ != nullptr && std::find(unobserved_outputs_->begin(), unobserved_outputs_->end(), d.name) != unobserved_outputs_->end()) {
      // No instance reads this port: the same constant on both sides, so it is
      // never a compare point (see Lec_options::unobserved_outputs).
      out.outputs[d.name] = Val{bv_const(tm_, 1, 0), 1, false};
      continue;
    }
    auto occurrence_spin = output_view.lift(spin);
    auto output_drivers = occurrence_spin.get_driver_pins();
    if (output_drivers.empty()) {
      if (!x_dontcare_) {
        return fail("output '" + d.name + "' is undriven");
      }
      // An undriven REFERENCE output is Verilog's `x`: every bit is don't-care,
      // so any implementation value is a legal refinement (the lg: reference of
      // a yosys-read design that never assigns an output port).
      int uw = gu::real_width(spin, *gio, d.name);
      if (uw == 0) {
        uw = 1;
      }
      Val uv{bv_const(tm_, uw, 0), uw, !gio->is_unsign(d.name)};
      uv.x_mask = tm_.mkTerm(Kind::BITVECTOR_NOT, {bv_const(tm_, uw, 0)});
      out.outputs[d.name] = uv;
      continue;
    }
    out.cone_seed[d.name] = output_drivers.front();
    bool ok = true;
    Val v = driver_val(output_drivers.front(), ok);
    if (!ok) {
      return fail("output '" + d.name + "' driver not encodable (missing " + missing_driver_text() + ", values " + std::to_string(pin2val.size())
                  + (pin2val.empty() ? ")" : ", first " + occurrence_key_text(pin2val.begin()->first) + ")"));
    }
    int ow = gu::real_width(spin, *gio, d.name);
    if (ow == 0) {
      // A width-less output port is a 1-bit scalar (Verilog: a port with no
      // range is one bit) — NOT the width of whatever drives it. Defaulting to
      // the driver width left a scalar output carrying a wide internal value
      // (e.g. a 65-bit mux feeding a 1-bit `busy_o`), which then mismatched the
      // other reader's correctly-1-bit output. fit() truncates the driver to it.
      ow = 1;
    }
    Val ov{fit(v, ow), ow, !gio->is_unsign(d.name)};
    ov.x_mask = fit_x_mask_to(tm_, v, ow);
    if (release_dontcare && spin.attr(livehd::attrs::drive_port).has()) {
      if (output_names.empty()) {
        output_names = port_of(gio->get_output_pin_decls());
      }
      if (const auto it = output_names.find(spin.attr(livehd::attrs::drive_port).get()); it != output_names.end()) {
        // The mask itself, also when no instance reads its port (unobserved_outputs).
        const auto mask_drivers = output_view.lift(g->get_output_pin(it->second)).get_driver_pins();
        Val drive{bv_const(tm_, ow, 0), ow, false};  // undriven: unknown
        if (!mask_drivers.empty()) {
          drive = driver_val(mask_drivers.front(), ok);
          if (!ok) {
            return fail("output '" + std::string(it->second) + "' driver not encodable (missing " + missing_driver_text() + ")");
          }
        }
        add_x(ov, released_bits(drive, ow));
      }
    }
    out.outputs[d.name] = ov;
  }

  // Valid-qualified outputs (formal.lec.valid_outputs): the payload reads as 0
  // while its valid is clear, on every side, so only valid cycles compare it.
  // The valid output keeps its own exact compare point. An unknown (X) valid
  // bit leaves the payload's own X plane in force (never widened), so the
  // qualification can only drop a compare where the valid is KNOWN low.
  if (valid_outputs_ != nullptr && sub_depth_ == 0) {
    for (const auto& [payload, valid] : *valid_outputs_) {
      auto pit = out.outputs.find(payload);
      auto vit = out.outputs.find(valid);
      if (pit == out.outputs.end() || vit == out.outputs.end() || payload == valid) {
        continue;
      }
      const Val& vv = vit->second;
      Term on = tm_.mkTerm(Kind::DISTINCT, {vv.term, bv_const(tm_, vv.width, 0)});
      if (!vv.x_mask.isNull()) {
        // valid may be X: qualify only where it is known low.
        Term known_low = tm_.mkTerm(Kind::EQUAL, {tm_.mkTerm(Kind::BITVECTOR_OR, {vv.term, vv.x_mask}), bv_const(tm_, vv.width, 0)});
        on = tm_.mkTerm(Kind::NOT, {known_low});
      }
      Val& pv = pit->second;
      pv.term = tm_.mkTerm(Kind::ITE, {on, pv.term, bv_const(tm_, pv.width, 0)});
      if (!pv.x_mask.isNull()) {
        pv.x_mask = tm_.mkTerm(Kind::ITE, {on, pv.x_mask, bv_const(tm_, pv.width, 0)});
      }
    }
  }

  return out;
}

}  // namespace livehd::lec
