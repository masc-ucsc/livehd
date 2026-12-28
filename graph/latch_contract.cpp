// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "latch_contract.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "cell.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "inline_sub.hpp"
#include "mask_eval.hpp"

namespace livehd::latch_contract {

namespace gu = livehd::graph_util;

namespace {

// ---------------------------------------------------------------------------
// Phase resolution: walk a control cone (a clock_pin, or a latch's enable) back
// to the ROOT net that drives it, counting inversions on the way.
//
// This is what lets `if clk { … }` and `if !clk { … }` be recognized as the
// SAME net at OPPOSITE parity — i.e. as a master/slave pair rather than two
// unrelated latches. Without it, tolg's per-latch mux/eq nodes make every
// enable look like a distinct signal and rule C below could never fire (or,
// worse, would fire on master/slave).
//
// The shapes traversed are exactly the ones tolg and the readers emit for a
// boolean control:
//   Mux(s, 0, 1)   the `cond ? 1 : 0` enable shape  -> follow the SELECTOR
//   EQ(x, 0)       boolean negation                 -> follow x, flip parity
//   EQ(x, 1)       boolean identity                 -> follow x
//   Xor(x, 1)      canonical u1 boolean negation    -> follow x, flip parity
//   Xor(x, 0)      boolean identity                 -> follow x
//   Or(x, 0)      zero padding / wire buffer       -> follow x
//   Not(x)                                          -> follow x, flip parity
//   Get_mask/Sext  width/sign adjust (identity)     -> follow the value
// Anything else is treated as the root. A cone we cannot decode simply resolves
// to itself, which makes two such cones compare UNEQUAL — the conservative
// direction for rule C (it can only fail to fire, never fire spuriously).
template <typename Pin>
struct Phase_t {
  Pin net;
  bool inverted = false;
};
using Phase = Phase_t<hhds::Pin_class>;

template <typename Pin>
bool const_is(const Pin& p, int64_t want) {
  if (p.is_invalid() || !p.is_const()) {
    return false;
  }
  const auto& c = gu::const_of(p);
  return c.is_just_i64() && c.to_just_i64() == want;
}

// `stop_at_clock_cell` keeps the walk on the OUTSIDE of a gate. The default
// (false) canonicalizes a gated net to its reference clock, which is what every
// commit-class consumer wants. The formal phase scheduler needs the opposite:
// it must step a CHAIN of gates one cell at a time so that every cell's enable
// lands in the combined guard (`gate(gate(clk,en0),en1)` -> `en0 & en1`);
// hopping straight to the root would silently drop the inner enable.
template <typename Pin>
Phase_t<Pin> resolve_phase(Pin p, bool stop_at_clock_cell = false) {
  Phase_t<Pin> ph;
  ph.net = p;
  for (int hops = 0; hops < 64 && !ph.net.is_invalid(); ++hops) {
    if (gu::is_graph_input_pin(ph.net) || ph.net.is_const()) {
      break;
    }
    auto n = ph.net.get_master_node();
    auto op = gu::type_op_of(n);

    if (op == Ntype_op::Mux) {
      // `cond ? 1 : 0` (or its negation `cond ? 0 : 1`): the phase is the
      // selector's, inverted when the arms are swapped. Any other mux is data,
      // not a control shape -> stop.
      Pin sel, arm0, arm1;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        const auto pid = in.get_port_id();
        if (pid == 0) {
          sel = in.driver;
        } else if (pid == 1) {
          arm0 = in.driver;
        } else if (pid == 2) {
          arm1 = in.driver;
        }
      }
      if (sel.is_invalid() || arm0.is_invalid() || arm1.is_invalid()) {
        break;
      }
      if (const_is(arm0, 0) && !const_is(arm1, 0)) {
        ph.net = sel;  // cond ? nonzero : 0  -> same parity as cond
        continue;
      }
      if (!const_is(arm0, 0) && const_is(arm1, 0)) {
        ph.net = sel;  // cond ? 0 : nonzero -> inverted
        ph.inverted = !ph.inverted;
        continue;
      }
      break;  // a data mux: this is the root as far as phase goes
    }

    if (op == Ntype_op::EQ) {
      // Boolean compare against a constant: `x == 0` negates, `x == 1` is the
      // identity. tolg emits `(x == 0) == 0` for a plain `if x`, so this arm is
      // walked twice and the parity comes out even — which is why an explicit
      // `if !clk` (one extra negation) reliably lands on the opposite parity.
      Pin a, b;
      int cnt = 0;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        (cnt++ == 0 ? a : b) = in.driver;
      }
      if (cnt != 2) {
        break;
      }
      Pin val;
      Pin cst;
      if (b.is_const()) {
        val = a;
        cst = b;
      } else if (a.is_const()) {
        val = b;
        cst = a;
      } else {
        break;  // comparing two real signals: a data compare, not a phase shape
      }
      if (const_is(cst, 0)) {
        ph.inverted = !ph.inverted;
        ph.net = val;
        continue;
      }
      if (const_is(cst, 1)) {
        ph.net = val;
        continue;
      }
      break;
    }

    if (op == Ntype_op::Or) {
      // Named wires and emitted Verilog width adjustments can leave an Or
      // buffer between an inversion and its latch/clock. Only one live
      // operand plus zero constants is an identity; a real OR gate stays opaque.
      Pin live;
      bool identity = true;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        if (const_is(in.driver, 0)) {
          continue;
        }
        if (!live.is_invalid() || in.driver.is_const()) {
          identity = false;
          break;
        }
        live = in.driver;
      }
      if (!identity || live.is_invalid()) {
        break;
      }
      ph.net = live;
      continue;
    }

    if (op == Ntype_op::Xor) {
      // lesssign's canonical logical negation is `u1 ^ 1`. Treat only the
      // exact two-input boolean form as phase shaping; an n-ary/data XOR is a
      // genuine computed control root and must remain opaque.
      Pin val;
      Pin cst;
      int cnt = 0;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        ++cnt;
        if (in.driver.is_const()) {
          if (!cst.is_invalid()) {
            break;
          }
          cst = in.driver;
        } else {
          if (!val.is_invalid()) {
            break;
          }
          val = in.driver;
        }
      }
      if (cnt != 2 || val.is_invalid() || cst.is_invalid()) {
        break;
      }
      // `x ^ 1` is a logical negation ONLY for a u1 `x`; on anything wider it
      // flips bit 0 alone and the result is not the inverted phase of `x`.
      // Refusing here just leaves the XOR as the (opaque) control root, which
      // is the conservative direction.
      if (gu::bits_of(val) != 1 || !gu::is_unsign(val)) {
        break;
      }
      if (const_is(cst, 1)) {
        ph.inverted = !ph.inverted;
        ph.net = val;
        continue;
      }
      if (const_is(cst, 0)) {
        ph.net = val;
        continue;
      }
      break;
    }

    if (op == Ntype_op::Not) {
      Pin a;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        a = in.driver;
        break;
      }
      if (a.is_invalid()) {
        break;
      }
      ph.inverted = !ph.inverted;
      ph.net = a;
      continue;
    }

    if (op == Ntype_op::And) {
      // `x & 1` — the 1-bit WIDTH MASK the slang reader puts on a boolean
      // control (`always @(posedge ~clk)` arrives as
      // `And(Not(Get_mask(clk)), 1)`). Identity for phase purposes, so follow
      // the value and leave the parity alone. Deliberately narrow: an `And`
      // whose operands are BOTH real signals is an ICG cone (`clk & en`), and
      // treating that as an identity would silently drop the enable.
      Pin val;
      bool masked = false;
      int cnt = 0;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        ++cnt;
        if (const_is(in.driver, 1) || const_is(in.driver, -1)) {
          masked = true;
        } else {
          val = in.driver;
        }
      }
      if (cnt != 2 || !masked || val.is_invalid()) {
        break;  // an ICG cone or something else: this node IS the root
      }
      ph.net = val;
      continue;
    }

    if (op == Ntype_op::Get_mask || op == Ntype_op::Sext) {
      // Width / sign adjust wrappers tolg puts on a typed port read: identity
      // for phase purposes. Follow the VALUE operand (port 'a'/first edge).
      auto a = gu::first_value_driver(n);
      if (a.is_invalid()) {
        break;
      }
      ph.net = a;
      continue;
    }

    if (op == Ntype_op::Ror) {
      // Reduce-OR of ONE bit is that bit. The yosys-slang reader spells `!clk`
      // as `Mux(Ror(clk), 1, 0)` and `(Ror(clk) == 0)`, and stopping here made
      // the Ror node the root -- so `always_latch if (!clk_i) q <= d` was filed
      // as a DATA-gated latch whose enable and din kept reading the clock after
      // normalization (CORE-ET B01's enable latches; values_with_root already
      // carried this rule for the same reason). A wider operand genuinely
      // reduces, so it stays the root.
      Pin a;
      int cnt = 0;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        a = in.driver;
        ++cnt;
      }
      if (cnt != 1 || a.is_invalid() || gu::bits_of(a) != 1) {
        break;
      }
      ph.net = a;
      continue;
    }

    if (op == Ntype_op::Clock_cell) {
      if (stop_at_clock_cell) {
        break;  // the cell IS the root for this caller (see the parameter note)
      }
      // A gated clock's ROOT is its REFERENCE clock: the cell is an
      // enable, not a new clock domain, so a gated flop and an ungated one on
      // the same reference share ONE commit class and therefore one slot.
      //
      // Stopping here instead would make the cell's own output a root, and
      // Design_clocks' ctor would then insert it into roots_ -- so `is_clock`
      // would start answering true for gated nets, a second "clock domain"
      // would appear out of nowhere, and two flops that commit on the very same
      // edge would land in different slots. That is the pollution the header
      // warns about for the And case, in a new costume.
      //
      // `invert` is the ACTIVE-LOW GATE FLAVOUR (`clk | ~en_latch`, minion's
      // prim_clk_gate_n), NOT an inverted output. Both flavours transition on
      // exactly the same reference edges -- `clk & en` idles LOW and `clk | ~en`
      // idles HIGH, but neither moves while the enable is deasserted -- so the
      // consumer's edge is UNCHANGED and the parity bit must not flip here.
      // What the flavour does change is WHEN THE ENABLE IS SAMPLED: an ordinary
      // gate latches it while the clock is LOW (pre-rise), the active-low one
      // while it is HIGH (pre-fall). That is a scheduling fact, carried by the
      // phase schedule's guard sample point, not a parity.
      auto ref = gu::get_driver_of_sink_name(ph.net.get_master_node(), "clk_ref");
      if (ref.is_invalid()) {
        break;
      }
      ph.net = ref;
      continue;
    }

    break;  // anything else: this node IS the root
  }
  return ph;
}

// The enable's EFFECTIVE parity, folding in the polarity pin. `posclk` on a
// Latch is the ENABLE POLARITY: known-false = active LOW, which
// flips the transparent level and therefore the phase.
Phase latch_phase(const hhds::Node_class& n) {
  Phase ph = resolve_phase(gu::get_driver_of_sink_name(n, "enable"));
  auto pc = gu::get_driver_of_sink_name(n, "posclk");
  if (pc.is_known_false()) {
    ph.inverted = !ph.inverted;
  }
  return ph;
}

// ---------------------------------------------------------------------------
// Backward combinational reach: which STATE elements' outputs feed `start`,
// walking only through combinational nodes.
//
// `hold_owner` (when valid) is the latch whose own hold mux must be exempted:
// tolg bakes `din = cond ? d : q` into EVERY Pyrope/slang latch, so every such
// latch has a STRUCTURAL q-to-own-D path that is not a real one. The exemption
// is narrow on purpose — only an operand that is DIRECTLY that latch's q is
// skipped, so `q + 1` (where q reaches din through a Sum) is still caught.
// `cut`, when valid, is walked as a LEAF: the pin is not expanded and
// contributes nothing. Rule C passes the destination latch's window root there
// -- see its use below for why a path through that one pin cannot carry
// anything into the value the latch passes while it is open.
void comb_reach(const hhds::Pin_class& start, const hhds::Node_class& hold_owner, absl::flat_hash_set<hhds::Class_index>& hit_state,
                const hhds::Pin_class& cut = {}) {
  if (start.is_invalid()) {
    return;
  }
  absl::flat_hash_set<hhds::Class_index> seen;
  std::vector<hhds::Pin_class> work{start};
  const bool has_owner = !hold_owner.is_invalid();
  const auto owner_q = has_owner ? hold_owner.get_driver_pin(0) : hhds::Pin_class{};
  if (has_owner && !owner_q.is_invalid() && start.get_class_index() == owner_q.get_class_index()) {
    return;  // an unwritten latch holds its Q directly; no transparent update
  }

  while (!work.empty()) {
    auto p = work.back();
    work.pop_back();
    if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
      continue;
    }
    if (!cut.is_invalid() && p.get_class_index() == cut.get_class_index()) {
      continue;  // pinned by the caller: a fixed value, so nothing flows through it
    }
    if (!seen.insert(p.get_class_index()).second) {
      continue;
    }
    auto n = p.get_master_node();
    auto op = gu::type_op_of(n);
    if (gu::is_type_register(n)) {
      hit_state.insert(n.get_class_index());
      continue;  // STOP at state: a path THROUGH a register is not combinational
    }
    if (op == Ntype_op::Sub) {
      continue;  // opaque instance: not traversed (conservative, may under-report)
    }
    const auto control_end = op == Ntype_op::Hotmux ? gu::hotmux_control_end(n) : 0;
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      auto drv = sink.get_driver_pin();
      // The hold-mux exemption applies to data arms of either mux encoding.
      const auto pid = sink.get_port_id();
      const bool data_arm = (op == Ntype_op::Mux && pid != 0) || (op == Ntype_op::Hotmux && !gu::is_hotmux_control(pid, control_end));
      if (has_owner && data_arm && !owner_q.is_invalid() && !drv.is_invalid() && drv.get_class_index() == owner_q.get_class_index()) {
        continue;
      }
      work.push_back(drv);
    }
  }
}

std::string latch_label(const hhds::Node_class& n) { return gu::debug_name(n); }

// `posclk` known-false on this node (negedge flop / active-LOW latch enable).
bool posclk_is_false(const hhds::Node_class& n) {
  auto pc = gu::get_driver_of_sink_name(n, "posclk");
  return pc.is_known_false();
}

}  // namespace

// ---------------------------------------------------------------------------
// Design_clocks

bool Design_clocks::name_looks_like_clock(std::string_view name) {
  // Token-wise on '_' boundaries, case-insensitively. `clk`, `clock`,
  // `core_clk`, `clk2`, `CLK` match; `clock_en`, `gclk_gate`, `clocked` do not.
  //
  // Deliberately narrow in BOTH directions, because both mistakes are silent
  // full-cycle errors under M8's slot table: calling a data enable a clock
  // re-slots real state, and calling a gate clock "data" drops a
  // transparent-LOW latch (commits on the RISE, slot 0) into the LAST slot.
  // Hence the blocklist: a name that also carries an enable/gate word is a
  // gated or qualified signal, not the clock itself.
  static constexpr std::string_view kNotClock[] = {"en", "enable", "gate", "gated", "sel", "valid", "vld", "req", "ack", "data", "d", "q"};

  std::string lower;
  lower.reserve(name.size());
  for (char c : name) {
    lower.push_back(static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c));
  }

  auto tok_is_clock = [](std::string_view t) {
    for (std::string_view base : {std::string_view{"clk"}, std::string_view{"clock"}}) {
      if (t.size() < base.size() || t.substr(0, base.size()) != base) {
        continue;
      }
      const auto rest = t.substr(base.size());  // `clk2`, `clock1` — a numbered domain
      if (rest.empty()) {
        return true;
      }
      if (std::all_of(rest.begin(), rest.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        return true;
      }
    }
    return false;
  };

  bool saw_clock = false;
  size_t pos = 0;
  while (pos <= lower.size()) {
    const size_t end = std::min(lower.find('_', pos), lower.size());
    const auto tok = std::string_view{lower}.substr(pos, end - pos);
    for (auto bad : kNotClock) {
      if (tok == bad) {
        return false;
      }
    }
    saw_clock = saw_clock || tok_is_clock(tok);
    pos = end + 1;
  }
  return saw_clock;
}

Control_root control_root(hhds::Pin_class p, bool stop_at_clock_cell) {
  const Phase ph = resolve_phase(p, stop_at_clock_cell);
  return Control_root{ph.net, ph.inverted};
}

Occurrence_control_root control_root(hhds::Occurrence_pin p, bool stop_at_clock_cell) {
  const auto ph = resolve_phase(p, stop_at_clock_cell);
  return Occurrence_control_root{ph.net, ph.inverted};
}

hhds::Pin_class sink_driver_hier(const hhds::Node_class& n, std::string_view sink_name) {
  const auto pid = Ntype::get_sink_pid(gu::type_op_of(n), sink_name);
  for (auto sink : n.inp_sorted_pins()) {  // read-only walk
    if (sink.get_port_id() == pid) {
      return sink.get_driver_pin();
    }
  }
  return {};
}

hhds::Occurrence_pin sink_driver_hier(const hhds::Occurrence_node& n, std::string_view sink_name) {
  const auto pid = Ntype::get_sink_pid(gu::type_op_of(n), sink_name);
  // The hier twin of the flat walk above, and the same two levels
  // Occurrence_node::inp_edges() ran internally: sink pins in SORTED order,
  // then the drivers of each. SORTED is load-bearing -- the raw inp_pins()
  // omits the node-as-pin (port 0), which is a real operand slot. PLURAL keeps
  // it edge-for-edge: a sink may carry more than one driver, and the first of
  // them is the edge the old walk reached first.
  for (auto sink : n.inp_sorted_pins()) {  // read-only walk
    if (sink.get_port_id() == pid) {
      for (auto driver : sink.get_driver_pins()) {
        return driver;
      }
    }
  }
  return {};
}

Design_clocks::Design_clocks(hhds::Graph* g, bool hier, const ankerl::unordered_dense::set<hhds::Gid>* opaque) {
  if (g == nullptr) {
    return;
  }
  auto record = [&](const auto& n, const auto& clk) {
    const auto op = gu::type_op_of(n);
    if (op != Ntype_op::Flop && op != Ntype_op::Fflop) {
      return;
    }
    if (clk.is_invalid()) {
      implicit_clock_ = true;  // `reg x = 0`: the module's own clock
      return;
    }
    const auto root = resolve_phase(clk).net;
    if (root.is_invalid()) {
      return;
    }
    roots_.insert(root_key(root));
    if (gu::is_graph_input_pin(root)) {
      input_names_.insert(std::string(gu::pin_name_of(root)));
      return;
    }
    // A domain may have no ungated flop to identify its primary clock. In a
    // latch-based gate one operand also opens/closes the latch producing the
    // other operand. This identifies the clock even after DEF port renaming.
    const auto gate = root.get_master_node();
    const auto gate_op = gu::type_op_of(gate);
    if (gate_op != Ntype_op::And && gate_op != Ntype_op::Or) {
      return;
    }
    using Pin = std::decay_t<decltype(root)>;
    std::array<Pin, 2> operands;
    size_t count = 0;
    for (const auto& edge : gu::inp_sink_drivers(gate)) {
      if (count == operands.size()) {
        return;
      }
      operands[count++] = edge.driver;
    }
    if (count != operands.size()) {
      return;
    }
    for (size_t i = 0; i < operands.size(); ++i) {
      const auto clock = resolve_phase(operands[i], true);
      const auto held = resolve_phase(operands[1 - i], true);
      if (clock.net.is_invalid() || !gu::is_graph_input_pin(clock.net)
          || gu::bits_of(clock.net, *clock.net.get_graph()->get_io(), gu::pin_name_of(clock.net)) != 1 || held.net.is_invalid() || held.net.is_const()
          || gu::is_graph_input_pin(held.net) || gu::type_op_of(held.net.get_master_node()) != Ntype_op::Latch) {
        continue;
      }
      const auto window = resolve_phase(sink_driver_hier(held.net.get_master_node(), "enable"), true);
      if (!window.net.is_invalid() && window.net == clock.net) {
        // The phase planner separately checks the latch polarity and guard.
        roots_.insert(root_key(clock.net));
        input_names_.insert(std::string(gu::pin_name_of(clock.net)));
      }
    }
  };
  if (hier) {
    if (opaque != nullptr) {
      auto policy = [&](const hhds::Instance_site& site) {
        return opaque->contains(site.target_gid()) ? hhds::Instance_action::opaque : hhds::Instance_action::descend;
      };
      for (auto n : g->grouped_hierarchy(policy).nodes()) {
        const auto op = gu::type_op_of(n);
        if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
          record(n, sink_driver_hier(n, "clock_pin"));
        }
      }
    } else {
      for (auto n : g->grouped_hierarchy().nodes()) {
        const auto op = gu::type_op_of(n);
        if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
          record(n, sink_driver_hier(n, "clock_pin"));
        }
      }
    }
  } else {
    for (auto n : g->body().nodes()) {
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
        record(n, gu::get_driver_of_sink_name(n, "clock_pin"));
      }
    }
  }
}

bool Design_clocks::is_clock(const hhds::Pin_class& root) const {
  if (root.is_invalid()) {
    return false;
  }
  if (roots_.contains(root_key(root))) {
    return true;
  }
  // Name fallback, ONLY for a graph input. An internal node's name is a
  // compiler artifact, so matching it would be pattern-matching on tolg's
  // temporaries. See the ICG trap in encode.cpp: this same "is it a clock?"
  // question, answered by "is it an input?", classified the ENABLE of `clk & en`
  // as a clock and silently produced no gating at all.
  if (!gu::is_graph_input_pin(root)) {
    return false;
  }
  return name_looks_like_clock(gu::pin_name_of(root));
}

bool Design_clocks::is_clock(const hhds::Occurrence_pin& root) const {
  if (root.is_invalid()) {
    return false;
  }
  // Keyed by (body gid, class index): the occurrence PATH is deliberately not
  // part of the key — a clock root of body B is a clock root at every occurrence
  // of B — but the body identity is, or bodies alias (see Root_key).
  if (roots_.contains(root_key(root))) {
    return true;
  }
  return gu::is_graph_input_pin(root) && name_looks_like_clock(gu::pin_name_of(root));
}

// ---------------------------------------------------------------------------

std::string Commit_class::net_key() const {
  if (implicit_clock) {
    return "\x01implicit";  // one canonical name for the module clock, on BOTH miter sides
  }
  if (net.is_invalid()) {
    return "\x01unresolved";
  }
  if (gu::is_graph_input_pin(net)) {
    return std::string(gu::pin_name_of(net));
  }
  // An internal root: identify it by the node it drives plus the port. Stable
  // within a graph, which is all a slot assignment needs (the miter-wide rule
  // is that BOTH sides normalize, not that internal keys match across sides).
  return "\x02" + std::to_string(static_cast<uint64_t>(net.get_class_index().value));
}

// Is a mux's DON'T-CARE arm the one reached while the latch is CLOSED?
//
// An X arm only means "holds" when it is selected exactly on the phase the
// latch is shut. Comparing the selector's ROOT against the window's root is not
// enough, and is actively unsound: with enable `!clk`, selector `clk` and arms
// {X, d}, the X is selected while the latch is OPEN -- so the latch passes X --
// yet a root-only test accepts and hands back `d`, a defined value the design
// never passes. `DontCareOnTheOpenPhaseIsNotAHoldArm` in latch_contract_test is
// exactly that design, and it fails against the root-only form.
//
// So the polarity and the ARM MAPPING both have to agree. `x_index` is 0 for
// the sel-FALSE arm (sink pid 1) and 1 for the sel-TRUE arm (pid 2), which is
// cgen's own two-arm mapping (`if (sel) arm1 else arm0`, cgen_verilog.cpp
// process_mux). Anything this cannot decide returns false and the mux keeps its
// value semantics.
// The hold arm of a two-arm mux, resolved ONCE for both overloads.
//
// `q_arm` is the latch's own Q feedback (tolg's spelling); `x_index`/`x_drv`
// describe a single don't-care arm (the yosys reader's spelling), and `other`
// is the value arm that would be peeled to. Everything here fails CLOSED: a mux
// that is not exactly two arms, an arm reached by more than one driver, a
// selector reached by anything but exactly one driver, or more than one
// don't-care, all leave `ok` false and the mux keeps its value semantics.
//
// The two overloads had already drifted apart once -- the don't-care spelling
// was taught to the flat one alone -- so they share this now rather than
// carrying two subtly different loops.
// THE setundef=zero SPELLING. `yosys.setundef=zero` -- which every CORE-ET and
// CVA6 row is compiled with -- turns the reader's don't-care hold arm `1'sb?`
// into a KNOWN constant, so prim_clk_gate's enable latch arrives as
// `Mux(Ror(clk), 0, en)`. What made the X arm safe to peel was never its value:
// it is selected only on the phase the latch is SHUT, and a shut latch does not
// read its input. The same holds for any constant there. So a mux with no X arm,
// exactly one KNOWN-constant arm and one non-constant arm offers that constant
// as the hold-arm candidate (`x_index`/`x_drv`), and `x_arm_is_the_hold_arm`
// still has to prove the phase before anything is peeled -- a constant reached
// while the latch is OPEN keeps value semantics exactly as before. Left a value
// mux, the arm handed to a gate bypass and to a retyped latch's din read the
// CLOCK as data (`we & (clk ? 0 : en)` on a memory write enable).
template <typename Pin>
struct Mux_arms {
  bool ok = false;  // exactly two arms, each with exactly one driver
  bool has_q_arm = false;
  int n_arms = 0;
  int x_index = -1;  // -1 none, -2 ambiguous; else 0 = sel-FALSE arm, 1 = sel-TRUE
  Pin sel;
  Pin x_drv;
  Pin other;
  // BOTH arms known constants (`Ror(clk) ? 0 : 1`: a latch whose input is a
  // tied constant, under setundef=zero). Constness cannot say which is the
  // hold arm; the window phase can -- see hold_arm_of.
  bool both_known = false;
  Pin arm[2];
};

template <typename Node, typename Pin>
[[nodiscard]] Mux_arms<Pin> classify_mux_arms(const Node& mux, const Pin& q) {
  Mux_arms<Pin> r;
  int n_sel_drv = 0;
  int n_known = 0;  // arms driven by a KNOWN constant
  int n_value = 0;  // arms driven by anything else (not Q, not X)
  int k_index = -1;
  Pin k_drv;
  Pin v_drv;
  for (auto sink : mux.inp_sorted_pins()) {  // read-only walk
    const auto pid = static_cast<int>(sink.get_port_id());
    int n_drv = 0;
    Pin only;
    for (auto driver : sink.get_driver_pins()) {
      ++n_drv;
      if (n_drv == 1) {
        only = driver;
      }
    }
    if (pid == 0) {
      r.sel = only;
      n_sel_drv = n_drv;
      continue;
    }
    ++r.n_arms;
    if ((pid == 1 || pid == 2) && n_drv == 1) {
      r.arm[pid - 1] = only;
    }
    if (n_drv != 1 || only.is_invalid()) {
      r.x_index = -2;  // a multiply-driven or empty arm is not a single value
      continue;
    }
    if (only == q) {
      r.has_q_arm = true;
      continue;
    }
    if (only.is_const() && gu::const_of(only).has_unknowns()) {
      r.x_index = (r.x_index == -1) ? (pid - 1) : -2;  // pid1 -> 0, pid2 -> 1
      r.x_drv = only;
      continue;
    }
    if (only.is_const()) {
      ++n_known;
      k_index = pid - 1;
      k_drv = only;
    } else {
      ++n_value;
      v_drv = only;
    }
    if (r.other.is_invalid()) {
      r.other = only;
    }
  }
  r.ok = r.n_arms == 2 && n_sel_drv == 1 && !r.sel.is_invalid();
  // The setundef=zero spelling (see above): only when there is NO X arm and
  // NO Q arm, so every shape the X/Q logic already decides is untouched.
  if (r.ok && r.x_index == -1 && !r.has_q_arm && n_known == 1 && n_value == 1) {
    r.x_index = k_index;
    r.x_drv = k_drv;
    r.other = v_drv;
  }
  r.both_known = r.ok && r.x_index == -1 && !r.has_q_arm && n_known == 2 && !r.arm[0].is_invalid() && !r.arm[1].is_invalid();
  return r;
}

template <typename Node, typename Pin>
[[nodiscard]] bool x_arm_is_the_hold_arm(const Node& latch, const Pin& sel, int x_index) {
  const auto win = sink_driver_hier(latch, "enable");
  if (sel.is_invalid() || win.is_invalid()) {
    return false;
  }
  const auto sr = resolve_phase(sel, /*stop_at_clock_cell=*/true);
  const auto wr = resolve_phase(win, /*stop_at_clock_cell=*/true);
  if (sr.net.is_invalid() || wr.net.is_invalid() || !(sr.net == wr.net)) {
    return false;  // different roots: nothing ties the arm to the window
  }
  // The window's OPEN level, in the root's terms, with the active-low flavour
  // folded in exactly as latch_window_at does.
  const bool active_low = sink_driver_hier(latch, "posclk").is_known_false();
  const bool open_level = active_low ? wr.inverted : !wr.inverted;
  const bool closed_level = !open_level;
  // `sel` is 1 at root level L iff (L != sr.inverted).
  const int sel_at_close = (closed_level != sr.inverted) ? 1 : 0;
  return x_index == sel_at_close;
}

// The open arm of a hold mux on `latch`'s din, or invalid. A Q arm, a
// don't-care arm, or ONE known-constant arm is the hold arm when the window
// proves it (x_arm_is_the_hold_arm); with TWO constant arms, the one selected on
// the shut phase is the hold and the other is the open value.
template <typename Node, typename Pin>
[[nodiscard]] Pin open_arm_of(const Node& latch, const Mux_arms<Pin>& arms) {
  if (arms.has_q_arm) {
    return arms.other;
  }
  if (arms.ok && arms.x_index >= 0 && !arms.x_drv.is_invalid() && x_arm_is_the_hold_arm(latch, arms.sel, arms.x_index)) {
    return arms.other;
  }
  if (arms.both_known) {
    for (int idx = 0; idx < 2; ++idx) {
      if (x_arm_is_the_hold_arm(latch, arms.sel, idx)) {
        return arms.arm[1 - idx];
      }
    }
  }
  return Pin{};
}

namespace {
hhds::Pin_class replicated_bit(const hhds::Pin_class& p) {
  if (p.is_invalid() || p.is_const() || gu::type_op_of(p.get_master_node()) != Ntype_op::Sext) {
    return {};
  }
  const auto n = p.get_master_node();
  const auto pos = gu::get_driver_of_sink_name(n, "b");
  if (!pos.is_const() || !gu::const_of(pos).is_just_i64() || gu::const_of(pos).to_just_i64() != 1) {
    return {};
  }
  return gu::get_driver_of_sink_name(n, "a");
}

// The zero-hold mux can also be And(data, Sext(window, 1)). A wider
// selector would replicate only its low bit, so the phase test needs one bit.
hhds::Pin_class open_mask_data(const hhds::Node_class& latch, const hhds::Node_class& gate) {
  const auto ins = gu::inp_sink_drivers(gate);
  if (ins.size() == 2) {
    for (size_t i = 0; i < 2; ++i) {
      const auto sel = replicated_bit(ins[i].driver);
      if (!sel.is_invalid() && gu::bits_of(sel) == 1 && x_arm_is_the_hold_arm(latch, sel, 0)) {
        return ins[1 - i].driver;
      }
    }
  }
  return {};
}

// ---------------------------------------------------------------------------
// The OPEN value by evaluation (decision #20).
//
// latch_transparent_arm recognizes a hold mux by its SHAPE. An upstream
// rewrite is free to change that shape while keeping the value: aegraph turns
// CORE-ET B08's `if (!clock) q = f` hold mux into
// `Sext(Or(Shl(Mux(clock, x, 0), 1), And(clock == 0, f)), 1)`, which is
// `(!clock) & f` and passes `f` while the latch is open, yet has no Mux to peel.
// Returning din for it left the retyped flop reading the clock as data, and
// rule 4 charged the latch with reading its gate's enable latch
// (`coincident-commit-edge`).
//
// So when no hold mux is found and din still reads the window's root net, din
// is EVALUATED, bit by bit, with the root at its open level. A bit is a known
// constant, a bit of an existing pin that does not depend on the root, or
// unknown. When every bit of the result is bit i of ONE existing pin of the
// latch's width, that pin is the value the latch passes while open, exactly.
// Anything else -- an unknown bit, two pins, a shifted bit, a different width,
// a node this does not model on a path to the root -- returns invalid, and the
// caller keeps din (today's answer). Fail closed.
struct Open_bit {
  enum Kind : uint8_t { Zero, One, Ref, Unknown };
  Kind kind = Unknown;
  hhds::Pin_class pin;  // Ref: the pin
  int idx = 0;          // Ref: its bit
  [[nodiscard]] bool same(const Open_bit& o) const { return kind == o.kind && (kind != Ref || (pin == o.pin && idx == o.idx)); }
};
using Open_bits = std::vector<Open_bit>;

Open_bit open_and(const Open_bit& a, const Open_bit& b) {
  if (a.kind == Open_bit::Zero || b.kind == Open_bit::Zero) {
    return {Open_bit::Zero, {}, 0};
  }
  if (a.kind == Open_bit::One) {
    return b;
  }
  if (b.kind == Open_bit::One) {
    return a;
  }
  return a.same(b) ? a : Open_bit{};
}
Open_bit open_or(const Open_bit& a, const Open_bit& b) {
  if (a.kind == Open_bit::One || b.kind == Open_bit::One) {
    return {Open_bit::One, {}, 0};
  }
  if (a.kind == Open_bit::Zero) {
    return b;
  }
  if (b.kind == Open_bit::Zero) {
    return a;
  }
  return a.same(b) ? a : Open_bit{};
}
Open_bit open_xor(const Open_bit& a, const Open_bit& b) {
  if (a.kind == Open_bit::Zero) {
    return b;
  }
  if (b.kind == Open_bit::Zero) {
    return a;
  }
  if ((a.kind == Open_bit::One || a.kind == Open_bit::Zero) && (b.kind == Open_bit::One || b.kind == Open_bit::Zero)) {
    return {a.kind == b.kind ? Open_bit::Zero : Open_bit::One, {}, 0};
  }
  if (a.kind == Open_bit::Ref && a.same(b)) {
    return {Open_bit::Zero, {}, 0};
  }
  return {};
}
Open_bit open_not(const Open_bit& a) {
  if (a.kind == Open_bit::Zero) {
    return {Open_bit::One, {}, 0};
  }
  if (a.kind == Open_bit::One) {
    return {Open_bit::Zero, {}, 0};
  }
  return {};
}
// `v` holds a value's low bits; read it at `width`, sign-extended when `is_signed`.
Open_bits open_ext(Open_bits v, bool is_signed, int width) {
  if (static_cast<int>(v.size()) >= width) {
    v.resize(static_cast<size_t>(width));
    return v;
  }
  const Open_bit fill = (is_signed && !v.empty()) ? v.back() : Open_bit{Open_bit::Zero, {}, 0};
  v.resize(static_cast<size_t>(width), fill);
  return v;
}

class Open_eval {
public:
  Open_eval(hhds::Pin_class root, bool open_level) : root_(std::move(root)), open_level_(open_level) {}

  // Does `p`'s value depend combinationally on the root? A flop's or latch's Q
  // is state and stops the walk (the convention of rule 4's comb_state_reach);
  // everything else, an instance and a memory read included, is followed.
  // Over budget the answer is "yes", which can only make the result unknown.
  bool depends(const hhds::Pin_class& p) {
    if (p.is_invalid() || p.is_const()) {
      return false;
    }
    if (p == root_) {
      return true;
    }
    if (gu::is_graph_input_pin(p)) {
      return false;
    }
    const auto key = p.get_class_index();
    if (const auto it = dep_.find(key); it != dep_.end()) {
      return it->second;
    }
    if (--budget_ < 0) {
      return true;
    }
    dep_[key] = false;  // a combinational cycle reads as independent; budget still bounds it
    const auto n = p.get_master_node();
    const auto op = gu::type_op_of(n);
    bool d = false;
    if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Latch) {
      for (auto sink : n.inp_sorted_pins()) {  // read-only walk
        for (const auto& drv : sink.get_driver_pins()) {
          if (depends(drv)) {
            d = true;
            break;
          }
        }
        if (d) {
          break;
        }
      }
    }
    dep_[key] = d;
    return d;
  }

  // `p`'s integer value (signed when the pin is signed), as `width` bits.
  Open_bits eval(const hhds::Pin_class& p, int width) {
    if (width <= 0) {
      return {};
    }
    if (p.is_invalid()) {
      return Open_bits(static_cast<size_t>(width));
    }
    if (p.is_const()) {
      const auto& c = gu::const_of(p);
      Open_bits v(static_cast<size_t>(width));
      for (int i = 0; i < width; ++i) {
        if (!c.unknown_bit_test(i)) {
          v[static_cast<size_t>(i)] = {c.bit_test(i) ? Open_bit::One : Open_bit::Zero, {}, 0};
        }
      }
      return v;
    }
    const int own = gu::bits_of(p);
    const bool is_signed = !gu::is_unsign(p);
    if (own <= 0) {
      return Open_bits(static_cast<size_t>(width));
    }
    if (p == root_) {
      Open_bits v(static_cast<size_t>(own));
      if (own == 1) {
        v[0] = {open_level_ ? Open_bit::One : Open_bit::Zero, {}, 0};
      }
      return open_ext(std::move(v), is_signed, width);
    }
    if (!depends(p)) {
      Open_bits v(static_cast<size_t>(own));
      for (int i = 0; i < own; ++i) {
        v[static_cast<size_t>(i)] = {Open_bit::Ref, p, i};
      }
      return open_ext(std::move(v), is_signed, width);
    }
    const auto key = std::make_pair(p.get_class_index().value, own);
    if (const auto it = memo_.find(key); it != memo_.end()) {
      return open_ext(it->second, is_signed, width);
    }
    if (--budget_ < 0) {
      return Open_bits(static_cast<size_t>(width));
    }
    auto v = node_value(p, own);
    memo_[key] = v;
    return open_ext(std::move(v), is_signed, width);
  }

private:
  // The value of the node driving `p`, at its own width `w`. Only nodes on a
  // path to the root get here.
  Open_bits node_value(const hhds::Pin_class& p, int w) {
    Open_bits unknown(static_cast<size_t>(w));
    const auto n = p.get_master_node();
    const auto op = gu::type_op_of(n);
    if (p.get_port_id() != 0) {
      return unknown;
    }
    std::vector<hhds::Pin_class> ops;
    for (const auto& in : gu::inp_sink_drivers(n)) {
      ops.push_back(in.driver);
    }
    auto const_amount = [&](size_t k) -> std::optional<int> {
      if (ops.size() != 2 || !ops[k].is_const()) {
        return std::nullopt;
      }
      const auto& c = gu::const_of(ops[k]);
      if (c.has_unknowns() || !c.is_just_i64() || c.to_just_i64() < 0 || c.to_just_i64() > (1 << 20)) {
        return std::nullopt;
      }
      return static_cast<int>(c.to_just_i64());
    };
    switch (op) {
      case Ntype_op::And:
      case Ntype_op::Or :
      case Ntype_op::Xor: {
        if (ops.empty()) {
          return unknown;
        }
        Open_bits v = eval(ops[0], w);
        for (size_t k = 1; k < ops.size(); ++k) {
          const auto o = eval(ops[k], w);
          for (int i = 0; i < w; ++i) {
            auto& b = v[static_cast<size_t>(i)];
            const auto& c = o[static_cast<size_t>(i)];
            b = op == Ntype_op::And ? open_and(b, c) : op == Ntype_op::Or ? open_or(b, c) : open_xor(b, c);
          }
        }
        return v;
      }
      case Ntype_op::Not: {
        if (ops.size() != 1) {
          return unknown;
        }
        auto v = eval(ops[0], w);
        for (auto& b : v) {
          b = open_not(b);
        }
        return v;
      }
      case Ntype_op::Mux: {
        if (ops.size() < 2) {
          return unknown;
        }
        const int sw = gu::bits_of(ops[0]);
        const auto sel = eval(ops[0], sw > 0 ? std::min(sw, 30) : 0);
        if (sw <= 0 || sw > 30) {
          return unknown;
        }
        uint64_t idx = 0;
        for (int i = 0; i < sw; ++i) {
          const auto& b = sel[static_cast<size_t>(i)];
          if (b.kind == Open_bit::One) {
            idx |= uint64_t{1} << i;
          } else if (b.kind != Open_bit::Zero) {
            return unknown;  // the selector is not known with the latch open
          }
        }
        if (idx + 1 >= ops.size()) {
          return unknown;
        }
        return eval(ops[idx + 1], w);
      }
      case Ntype_op::SHL: {
        const auto k = const_amount(1);
        if (!k) {
          return unknown;
        }
        const auto a = eval(ops[0], w);
        Open_bits v(static_cast<size_t>(w), Open_bit{Open_bit::Zero, {}, 0});
        for (int i = *k; i < w; ++i) {
          v[static_cast<size_t>(i)] = a[static_cast<size_t>(i - *k)];
        }
        return v;
      }
      case Ntype_op::SRA: {
        const auto k = const_amount(1);
        if (!k) {
          return unknown;
        }
        const auto a = eval(ops[0], w + *k);
        return Open_bits(a.begin() + *k, a.end());
      }
      case Ntype_op::Sext: {
        // Op_Sext's meaning (LGraphModel `eval_op`): keep bits [0, pos) of the
        // operand's own bits and replicate bit pos-1; pos 0 is 0, and a pos past
        // the operand zero-extends it.
        const auto pos = const_amount(1);
        const int aw = gu::bits_of(ops.empty() ? hhds::Pin_class{} : ops[0]);
        if (!pos || aw <= 0) {
          return unknown;
        }
        Open_bits v(static_cast<size_t>(w), Open_bit{Open_bit::Zero, {}, 0});
        if (*pos == 0) {
          return v;
        }
        const auto a = eval(ops[0], aw);
        for (int i = 0; i < w; ++i) {
          if (*pos > aw) {
            v[static_cast<size_t>(i)] = i < aw ? a[static_cast<size_t>(i)] : Open_bit{Open_bit::Zero, {}, 0};
          } else {
            v[static_cast<size_t>(i)] = a[static_cast<size_t>(std::min(i, *pos - 1))];
          }
        }
        return v;
      }
      case Ntype_op::Get_mask: {
        const auto rng = gu::bit_range(n);
        if (!rng || ops.empty() || rng->first < 0 || rng->second <= rng->first) {
          return unknown;
        }
        const auto a = eval(ops[0], rng->second);
        Open_bits v(static_cast<size_t>(w), Open_bit{Open_bit::Zero, {}, 0});
        for (int i = 0; i < w && rng->first + i < rng->second; ++i) {
          v[static_cast<size_t>(i)] = a[static_cast<size_t>(rng->first + i)];
        }
        return v;
      }
      case Ntype_op::EQ: {
        // Known only when every operand bit is a known constant.
        if (ops.size() < 2) {
          return unknown;
        }
        int cw = 1;
        for (const auto& o : ops) {
          cw = std::max(cw, o.is_const() ? 64 : gu::bits_of(o));
        }
        cw += 1;  // room for a sign bit, so signed and unsigned operands compare as integers
        const auto first = eval(ops[0], cw);
        bool equal = true;
        for (size_t k = 0; k < ops.size(); ++k) {
          const auto o = eval(ops[k], cw);
          for (int i = 0; i < cw; ++i) {
            const auto& b = o[static_cast<size_t>(i)];
            if (b.kind != Open_bit::Zero && b.kind != Open_bit::One) {
              return unknown;
            }
            if (b.kind != first[static_cast<size_t>(i)].kind) {
              equal = false;
            }
          }
        }
        Open_bits v(static_cast<size_t>(w), Open_bit{Open_bit::Zero, {}, 0});
        v[0] = {equal ? Open_bit::One : Open_bit::Zero, {}, 0};
        return v;
      }
      case Ntype_op::Ror: {
        Open_bit acc{Open_bit::Zero, {}, 0};
        for (const auto& o : ops) {
          const int ow = gu::bits_of(o);
          if (ow <= 0 && !o.is_const()) {
            return unknown;
          }
          for (const auto& b : eval(o, ow > 0 ? ow : 64)) {
            acc = open_or(acc, b);
          }
        }
        Open_bits v(static_cast<size_t>(w), Open_bit{Open_bit::Zero, {}, 0});
        v[0] = acc;
        return v;
      }
      default: return unknown;  // not modeled, and on a path to the root
    }
  }

  hhds::Pin_class root_;
  bool open_level_;
  int budget_ = 20000;
  absl::flat_hash_map<hhds::Class_index, bool> dep_;
  std::map<std::pair<uint64_t, int>, Open_bits> memo_;
};

// The value latch `n` passes while open, found by evaluating `din` with the
// window's root at its open level; invalid unless it is exactly one existing
// pin of the latch's width that does not depend on the root.
hhds::Pin_class open_value_by_evaluation(const hhds::Node_class& n, const hhds::Pin_class& din, const hhds::Pin_class& q) {
  const auto win = sink_driver_hier(n, "enable");
  if (win.is_invalid() || din.is_invalid() || din.is_const()) {
    return {};
  }
  // A tied latch can have its own enable as data, directly or sign-replicated
  // by aegraph's word gate. While transparent that bit is the opening level.
  if (gu::bits_of(win) == 1 && gu::bits_of(din) == 1 && gu::bits_of(q) == 1) {
    if (din == win || replicated_bit(din) == win) {
      const bool low = sink_driver_hier(n, "posclk").is_known_false();
      return gu::create_const(*n.get_graph(), *Dlop::create_integer(low ? 0 : (gu::is_unsign(din) ? 1 : -1)));
    }
  }
  const auto wr = resolve_phase(win, /*stop_at_clock_cell=*/true);
  if (wr.net.is_invalid() || wr.net.is_const() || gu::bits_of(wr.net) != 1) {
    return {};
  }
  // The window's OPEN level in the root's terms, the active-low flavour folded
  // in exactly as x_arm_is_the_hold_arm does.
  const bool active_low = sink_driver_hier(n, "posclk").is_known_false();
  const bool open_level = active_low ? wr.inverted : !wr.inverted;
  Open_eval ev(wr.net, open_level);
  if (!ev.depends(din)) {
    return {};  // din does not read the window: it is already the through-value
  }
  const int w = gu::bits_of(q.is_invalid() ? din : q);
  if (w <= 0 || gu::bits_of(din) != w) {
    return {};
  }
  const auto v = ev.eval(din, w);
  if (v.empty() || v[0].kind != Open_bit::Ref) {
    return {};
  }
  const auto pin = v[0].pin;
  for (int i = 0; i < w; ++i) {
    const auto& b = v[static_cast<size_t>(i)];
    if (b.kind != Open_bit::Ref || !(b.pin == pin) || b.idx != i) {
      return {};
    }
  }
  if (pin == q || pin == din || gu::bits_of(pin) != w) {
    return {};
  }
  return pin;
}
}  // namespace

hhds::Pin_class latch_transparent_arm(const hhds::Node_class& n) {
  if (gu::type_op_of(n) != Ntype_op::Latch) {
    return {};
  }
  auto q = n.get_driver_pin(0);
  auto din = gu::get_driver_of_sink_name(n, "din");
  if (q.is_invalid() || din.is_invalid()) {
    return {};
  }
  if (!din.is_const() && !gu::is_graph_input_pin(din)) {
    if (gu::type_op_of(din.get_master_node()) == Ntype_op::And) {
      if (auto data = open_mask_data(n, din.get_master_node()); !data.is_invalid()) {
        return data;
      }
    }
    // Look THROUGH identity wiring to find the hold mux. The yosys reader does
    // not hand the latch a bare mux: CORE-ET's prim_clk_gate arrives as
    // `Sext(Get_mask(Mux(Ror(clk), 1'sb?, en|scan), [0,1)))`, and testing only
    // din's immediate master missed it entirely. resolve_phase already treats
    // Get_mask and Sext as identity wrappers for exactly this reason; this is
    // the same unwrap, bounded, and it stops at anything else.
    //
    // ONE BIT ONLY, and that restriction is not decoration. A Sext or Get_mask
    // on a WIDER latch is doing real width/sign work, and returning the value
    // from underneath it would silently drop that -- a lost top bit on a 4-bit
    // data latch. A gate ENABLE is one bit, and at one bit both wrappers really
    // are identity, so the unwrap is confined to exactly the case it was added
    // for.
    //
    // (An earlier comment here cited `abc_latch_gated`'s
    // `qg(ref=15 impl=14)` refutation as proof of this. That attribution is
    // withdrawn: the only experiment that isolated anything disabled the
    // single_edge HOLD path, and that made those tests pass. The restriction
    // rests on the argument above, not on that measurement.)
    auto probe = din;
    const bool one_bit_window = gu::bits_of(din) == 1;
    if (one_bit_window) {
      for (int hop = 0; hop < 8; ++hop) {
        const auto pn = probe.get_master_node();
        const auto po = gu::type_op_of(pn);
        if (po == Ntype_op::Get_mask) {
          // Only a window that STARTS at bit 0: the question is what drives the
          // latch's single bit, and `Get_mask(x,[5,6))` answers it with bit 5.
          const auto rng = gu::bit_range(pn);
          if (!rng || rng->first != 0) {
            break;
          }
        } else if (po != Ntype_op::Sext) {
          break;  // Sext preserves the low bits, so bit 0 survives it
        }
        const auto inner = gu::first_value_driver(pn);
        if (inner.is_invalid() || inner.is_const() || gu::is_graph_input_pin(inner)) {
          break;
        }
        probe = inner;
      }
    }
    auto mux = probe.get_master_node();
    if (gu::type_op_of(mux) == Ntype_op::Mux) {
      // tolg's hold-mux shape (`gate ? d : q`): the mux must be peeled, because
      // its condition reads the clock and, evaluated AT the sampling edge,
      // selects the stale Q. A mux with no Q arm is a genuine VALUE mux and
      // falls through: it is the through-value itself.
      // A HOLD ARM, in either of its two spellings. tolg writes "the latch
      // holds" as a Q feedback arm; the yosys reader writes it as a DON'T-CARE
      // constant -- CORE-ET's prim_clk_gate
      // (`always @(clk or en or scan) if (!clk) en_latch <= en | scan;`)
      // arrives as `Mux(Ror(clk), 1'sb?, en|scan)`. Both mean "not transparent
      // on this phase", and the reason to peel is the one stated above: the
      // selector reads the CLOCK, so evaluated AT the sampling edge it chooses
      // the non-through arm -- the stale Q for a Q arm, and X for a
      // don't-care, which leaves every flop behind the gate emitting `q = x`.
      //
      // The X spelling is only accepted when the arm is PROVABLY the closed
      // phase's; a don't-care reached while the latch is OPEN is a value the
      // latch really passes, and a mapped netlist is full of ordinary
      // don't-care muxes that must keep their semantics.
      const auto arms = classify_mux_arms(mux, q);
      const hhds::Pin_class other = open_arm_of(n, arms);
      if (arms.has_q_arm || !other.is_invalid()) {
        // When the mux was reached THROUGH wrappers, the arm replaces a 1-bit
        // din, so it has to be 1 bit itself. The intermediate width is
        // irrelevant (bit 0 of a mux is bit 0 of the arm it selects), but a
        // wider ARM would hand the latch a different value than it had.
        if (probe.get_class_index() != din.get_class_index() && !other.is_invalid() && gu::bits_of(other) != 1) {
          return din;
        }
        return other;  // invalid `other` fails closed, as before
      }
    }
  }
  // A din that still reads the window after the shape match: evaluate it with
  // the window open (decision #20; see open_value_by_evaluation). Exact or
  // nothing: when it does not reduce to one existing pin, din is returned as
  // before.
  if (const auto open = open_value_by_evaluation(n, din, q); !open.is_invalid()) {
    return open;
  }
  // After cprop::canonicalize_latch_holds the hold mux is stripped and the open
  // condition lives on `enable`, so din -- including a graph input, a const, a
  // Get_mask, or a residual value mux -- IS the value the latch passes through.
  return din;
}

std::optional<Latch_hold_path> latch_hold_path(const hhds::Node_class& n) {
  if (gu::type_op_of(n) != Ntype_op::Latch) {
    return std::nullopt;
  }
  const auto q = n.get_driver_pin(0);
  const auto din = gu::get_driver_of_sink_name(n, "din");
  if (q.is_invalid() || din.is_invalid()) {
    return std::nullopt;
  }
  Latch_hold_path path;
  auto probe = din;
  for (int hop = 0; hop < 8; ++hop) {
    if (probe.is_invalid() || probe.is_const() || gu::is_graph_input_pin(probe)) {
      return std::nullopt;
    }
    const auto pn = probe.get_master_node();
    const auto po = gu::type_op_of(pn);
    if (po == Ntype_op::Mux || po == Ntype_op::And) {
      if (path.chain.empty()) {
        return std::nullopt;  // a mux read directly is latch_transparent_arm's case
      }
      const auto value = po == Ntype_op::Mux ? open_arm_of(n, classify_mux_arms(pn, q)) : open_mask_data(n, pn);
      if (value.is_invalid()) {
        return std::nullopt;
      }
      path.value = value;
      path.mux_out = probe;
      return path;
    }
    // A bit-select wrapper: its VALUE is its lowest-pid operand and every other
    // operand (the range, the shift, the sign position) is a constant.
    if (po != Ntype_op::Get_mask && po != Ntype_op::Sext && po != Ntype_op::SRA) {
      return std::nullopt;
    }
    const auto inner = gu::first_value_driver(pn);
    if (inner.is_invalid()) {
      return std::nullopt;
    }
    bool first = true;
    for (const auto& in : gu::inp_sink_drivers(pn)) {
      if (first) {
        first = false;  // ascending pid: the value operand
        continue;
      }
      if (!in.driver.is_const()) {
        return std::nullopt;
      }
    }
    path.chain.push_back(pn);
    probe = inner;
  }
  return std::nullopt;
}

hhds::Pin_class rebuild_bit_select(hhds::Graph& g, const std::vector<hhds::Node_class>& chain, hhds::Pin_class bottom) {
  hhds::Pin_class below = bottom;
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    const auto& orig = *it;
    auto clone = gu::create_typed_node(g, gu::type_op_of(orig));
    bool value = true;  // ascending pid: the first sink is the value operand
    // Wiring the cloned selector mutates this same graph body.
    for (auto sink : orig.inp_pins_snapshot()) {
      const auto pid = static_cast<int>(sink.get_port_id());
      for (const auto& drv : sink.get_driver_pins()) {
        (value ? below : drv).connect_sink(gu::setup_sink_pid(clone, pid));
      }
      value = false;
    }
    const auto od = orig.get_driver_pin(0);
    auto cd = clone.create_driver_pin(0);
    gu::set_bits(cd, gu::bits_of(od));
    if (gu::is_unsign(od)) {
      gu::set_unsign(cd);
    } else {
      gu::set_sign(cd);
    }
    below = cd;
  }
  return below;
}

namespace {
struct Two_arm_mux {
  hhds::Pin_class sel, arm[2];
};
std::optional<Two_arm_mux> two_arm_mux(const hhds::Pin_class& p) {
  if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p) || gu::type_op_of(p.get_master_node()) != Ntype_op::Mux) {
    return std::nullopt;
  }
  Two_arm_mux m;
  int n = 0;
  for (const auto& in : gu::inp_sink_drivers(p.get_master_node())) {
    const auto pid = in.get_port_id();
    if (pid > 2) {
      return std::nullopt;
    }
    (pid == 0 ? m.sel : m.arm[pid - 1]) = in.driver;
    ++n;
  }
  if (n != 3 || m.sel.is_invalid() || m.arm[0].is_invalid() || m.arm[1].is_invalid()) {
    return std::nullopt;
  }
  return m;
}

void drop_named_sink(const hhds::Node_class& n, std::string_view pin) {
  const auto pid = Ntype::get_sink_pid(gu::type_op_of(n), pin);
  if (pid == hhds::Port_invalid) {
    return;
  }
  absl::InlinedVector<hhds::Pin_class, 4> doomed;  // snapshot, then delete
  for (auto sink : n.inp_sorted_pins()) {
    if (sink.get_port_id() == pid) {
      doomed.push_back(sink);
    }
  }
  for (const auto& sink : doomed) {
    sink.del_sink();
  }
}

// The two non-constant operands of a one-bit `want` (And or Or); nullopt for
// anything else. An identity constant is skipped: an odd one of an And (the
// slang reader's 1-bit width mask), a zero of an Or.
std::optional<std::pair<hhds::Pin_class, hhds::Pin_class>> gate2_operands(const hhds::Pin_class& p, Ntype_op want) {
  if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p) || gu::bits_of(p) != 1) {
    return std::nullopt;
  }
  const auto n = p.get_master_node();
  if (gu::type_op_of(n) != want) {
    return std::nullopt;
  }
  std::vector<hhds::Pin_class> ops;
  for (const auto& in : gu::inp_sink_drivers(n)) {
    if (in.driver.is_const()) {
      const auto& c = gu::const_of(in.driver);
      if (!c.has_unknowns() && c.is_just_i64() && (want == Ntype_op::And ? (c.to_just_i64() & 1) != 0 : c.to_just_i64() == 0)) {
        continue;
      }
      return std::nullopt;
    }
    if (gu::bits_of(in.driver) != 1) {
      return std::nullopt;
    }
    ops.push_back(in.driver);
  }
  if (ops.size() != 2) {
    return std::nullopt;
  }
  return std::make_pair(ops[0], ops[1]);
}

// x for a one-bit `EQ(x, 0)` / `Not(x)`; invalid otherwise (read-only).
hhds::Pin_class not_operand(const hhds::Pin_class& p) {
  if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
    return {};
  }
  const auto n = p.get_master_node();
  const auto op = gu::type_op_of(n);
  if (op != Ntype_op::EQ && op != Ntype_op::Not) {
    return {};
  }
  hhds::Pin_class x;
  int values = 0;
  bool zero = false;
  for (const auto& in : gu::inp_sink_drivers(n)) {
    if (op == Ntype_op::EQ && !zero && const_is(in.driver, 0)) {
      zero = true;
      continue;
    }
    x = in.driver;
    ++values;
  }
  if (values != 1 || (op == Ntype_op::EQ && !zero) || x.is_const() || gu::bits_of(x) != 1) {
    return {};
  }
  return x;
}

}  // namespace

// Defined below, next to the gated-latch checks.
namespace {
constexpr uint8_t kCan0 = 1;
constexpr uint8_t kCan1 = 2;
template <typename Pin>
uint8_t values_with_root(const Pin& p, const Pin& root, bool level, int depth, const std::vector<Pin>* assume = nullptr);

// The gate-level level-reset window (see lift_latch_level_resets): a window
// `gate | rst`, spelled as an Or or as `!(!gate & !rst)`, and data that is one
// constant whenever `rst` holds, whatever its shape (`V & !rst`, `!(V | rst)`,
// a copy of the reset function, ...).
struct Gate_level_reset {
  hhds::Pin_class rst, gate;
  bool direct = false;  // `rst` and `gate` as they are (the Or); false: their complements
  bool set = false;     // reset value 1
};
std::optional<Gate_level_reset> match_gate_level_reset(const hhds::Pin_class& enable, const hhds::Pin_class& din) {
  if (enable.is_invalid() || din.is_invalid()) {
    return std::nullopt;
  }
  const auto wph = resolve_phase(enable, /*stop_at_clock_cell=*/true);
  const bool direct = !wph.inverted;
  const auto win = gate2_operands(wph.net, direct ? Ntype_op::Or : Ntype_op::And);
  if (!win) {
    return std::nullopt;
  }
  auto split = [&](const hhds::Pin_class& rst, const hhds::Pin_class& gate) -> std::optional<Gate_level_reset> {
    const auto rph = resolve_phase(rst, /*stop_at_clock_cell=*/true);
    if (rph.net.is_invalid() || rph.net.is_const()) {
      return std::nullopt;
    }
    const auto v = values_with_root(din, rph.net, /*level=*/direct != rph.inverted, 0);
    if (v != kCan0 && v != kCan1) {
      return std::nullopt;
    }
    return Gate_level_reset{rst, gate, direct, v == kCan1};
  };
  const auto a = split(win->first, win->second);
  const auto b = split(win->second, win->first);
  if (!a || !b) {
    return a ? a : b;
  }
  // Both fit, e.g. a tied-off data bit. Either is exact; the gate is the one
  // operand that is itself an And (a gated clock).
  auto is_and = [](const hhds::Pin_class& p) {
    const auto ph = resolve_phase(p);
    return !ph.net.is_invalid() && !ph.net.is_const() && !gu::is_graph_input_pin(ph.net) && gu::type_op_of(ph.net.get_master_node()) == Ntype_op::And;
  };
  if (is_and(a->gate) == is_and(b->gate)) {
    return std::nullopt;
  }
  return is_and(a->gate) ? a : b;
}

bool known_nonzero(const hhds::Pin_class& p) {
  if (!p.is_const()) {
    return false;
  }
  const auto& c = gu::const_of(p);
  return !c.has_unknowns() && c.is_just_i64() && c.to_just_i64() != 0;
}
}  // namespace

bool is_gate_level_reset_window(const hhds::Pin_class& enable, const hhds::Pin_class& din) { return match_gate_level_reset(enable, din).has_value(); }

int lift_latch_level_resets(hhds::Graph* g) {
  if (g == nullptr) {
    return 0;
  }
  struct Lift {
    hhds::Node_class latch;
    hhds::Pin_class rst, gate;
    hhds::Pin_class open_value;  // V; invalid: `din` stays (the reset overrides it)
    bool active_low = false;
    bool negate_gate = false;   // `gate` holds g's complement: enable = !gate
    Dlop reset_value;
    std::vector<hhds::Node_class> chain;
  };
  std::vector<Lift> lifts;
  for (auto n : g->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Latch || !gu::get_driver_of_sink_name(n, "reset_pin").is_invalid()) {
      continue;
    }
    // The lift drives `initial`, `async` and `negreset`; a latch that already
    // carries one (a power-on initializer) keeps its form rather than gaining
    // a second driver.
    if (!gu::get_driver_of_sink_name(n, "initial").is_invalid() || !gu::get_driver_of_sink_name(n, "async").is_invalid()
        || !gu::get_driver_of_sink_name(n, "negreset").is_invalid()) {
      continue;
    }
    // The WINDOW: `Mux(rst, gate, K)` with K a nonzero constant on the reset arm.
    // resolve_phase walks exactly the identity shapes (1-bit masks, Sext,
    // a one-operand Or, ...) the rest of the pass trusts; an INVERTED result
    // would make the window the mux's complement, which is not this shape.
    const auto wph = resolve_phase(gu::get_driver_of_sink_name(n, "enable"), /*stop_at_clock_cell=*/true);
    if (gu::get_driver_of_sink_name(n, "posclk").is_known_false()) {
      continue;
    }
    const bool or_window = !wph.inverted && !wph.net.is_invalid() && !wph.net.is_const() && !gu::is_graph_input_pin(wph.net)
                           && gu::type_op_of(wph.net.get_master_node()) == Ntype_op::Or;
    if (wph.inverted || or_window) {
      // THE GATE-LEVEL SPELLING of the same latch, as a mapped netlist reaches
      // the checker once its cells are spliced (minion's write-commit latch on
      // a reset-less Liberty latch cell): match_gate_level_reset. One-bit
      // latches only; lifted as `reset_pin = !rst` with `negreset` (`rst`
      // without), `enable = gate`.
      if (gu::bits_of(n.get_driver_pin(0)) != 1) {
        continue;
      }
      const auto gm = match_gate_level_reset(gu::get_driver_of_sink_name(n, "enable"), gu::get_driver_of_sink_name(n, "din"));
      if (!gm) {
        continue;
      }
      Lift l;
      l.latch = n;
      l.rst = gm->rst;
      l.active_low = !gm->direct;
      l.reset_value = *Dlop::create_integer(gm->set ? 1 : 0);
      if (gm->direct) {
        l.gate = gm->gate;
      } else if (auto gp = not_operand(gm->gate); !gp.is_invalid()) {
        l.gate = gp;
      } else {
        l.gate = gm->gate;
        l.negate_gate = true;
      }
      lifts.push_back(std::move(l));
      continue;
    }
    const auto em = two_arm_mux(wph.net);
    if (!em) {
      continue;
    }
    int rst_arm = -1;  // the arm taken while the reset is ASSERTED: 1 = sel nonzero, 0 = sel zero
    if (known_nonzero(em->arm[1]) && !em->arm[0].is_const()) {
      rst_arm = 1;
    } else if (known_nonzero(em->arm[0]) && !em->arm[1].is_const()) {
      rst_arm = 0;
    }
    if (rst_arm < 0) {
      continue;
    }
    const auto gate = em->arm[1 - rst_arm];
    // The DATA: a bit select of `Mux(rst, V, RV)` -- the SAME selector pin, RV a
    // known constant on the same (reset) arm.
    std::vector<hhds::Node_class> chain;
    auto probe = gu::get_driver_of_sink_name(n, "din");
    std::optional<Two_arm_mux> dm;
    for (int hop = 0; hop < 8; ++hop) {
      if (probe.is_invalid() || probe.is_const() || gu::is_graph_input_pin(probe)) {
        break;
      }
      const auto pn = probe.get_master_node();
      const auto po = gu::type_op_of(pn);
      if (po == Ntype_op::Mux) {
        dm = two_arm_mux(probe);
        break;
      }
      if (po != Ntype_op::Get_mask && po != Ntype_op::Sext && po != Ntype_op::SRA) {
        break;
      }
      bool first = true, ok = true;
      for (const auto& in : gu::inp_sink_drivers(pn)) {
        if (!first && !in.driver.is_const()) {
          ok = false;
        }
        first = false;
      }
      if (!ok) {
        break;
      }
      chain.push_back(pn);
      probe = gu::first_value_driver(pn);
    }
    if (!dm || dm->sel != em->sel) {
      continue;
    }
    const auto rv_pin = dm->arm[rst_arm];
    const auto v_pin = dm->arm[1 - rst_arm];
    if (!rv_pin.is_const() || gu::const_of(rv_pin).has_unknowns() || v_pin.is_invalid()) {
      continue;
    }
    // This bit's reset value: RV through the same bit select, folded exactly as
    // cprop folds the three wrappers.
    Dlop rv = gu::const_of(rv_pin);
    bool fold = true;
    for (auto it = chain.rbegin(); it != chain.rend() && fold; ++it) {
      const auto op = gu::type_op_of(*it);
      if (op == Ntype_op::Get_mask) {
        const auto rng = gu::bit_range(*it);
        if (!rng) {
          fold = false;
          break;
        }
        rv = livehd::eval_get_mask(rv, rng->first, rng->second);
      } else {
        const auto b = gu::get_driver_of_sink_name(*it, "b");
        if (!b.is_const() || gu::const_of(b).has_unknowns()) {
          fold = false;
          break;
        }
        rv = op == Ntype_op::Sext ? *rv.sext_op(gu::const_of(b)) : *rv.sra_op(gu::const_of(b));
      }
      if (rv.has_unknowns() || rv.is_invalid() || rv.is_nil()) {
        fold = false;
      }
    }
    if (!fold) {
      continue;
    }
    lifts.push_back({n, em->sel, gate, v_pin, rst_arm == 0, false, rv, chain});
  }
  for (auto& l : lifts) {  // never mutate while iterating the body
    if (!l.open_value.is_invalid()) {
      const auto din = rebuild_bit_select(*g, l.chain, l.open_value);
      drop_named_sink(l.latch, "din");
      din.connect_sink(gu::setup_sink_by_name(l.latch, "din"));
    }
    drop_named_sink(l.latch, "enable");
    auto gate = l.gate;
    if (l.negate_gate) {
      auto eq = gu::create_typed_node(*g, Ntype_op::EQ);
      gate.connect_sink(gu::setup_sink_pid(eq, 0));
      gu::create_const(*g, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_pid(eq, 0));
      gate = eq.create_driver_pin(0);
      gu::set_bits(gate, 1);
    }
    gate.connect_sink(gu::setup_sink_by_name(l.latch, "enable"));
    l.rst.connect_sink(gu::setup_sink_by_name(l.latch, "reset_pin"));
    gu::create_const(*g, l.reset_value).connect_sink(gu::setup_sink_by_name(l.latch, "initial"));
    gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(l.latch, "async"));
    if (l.active_low) {
      gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(l.latch, "negreset"));
    }
  }
  return static_cast<int>(lifts.size());
}

hhds::Occurrence_pin latch_transparent_arm(const hhds::Occurrence_node& n) {
  if (gu::type_op_of(n) != Ntype_op::Latch) {
    return {};
  }
  auto q = n.get_driver_pin(0);
  auto din = gu::get_driver_of_sink_name(n, "din");
  if (q.is_invalid() || din.is_invalid()) {
    return {};
  }
  if (!din.is_const() && !gu::is_graph_input_pin(din)) {
    // Look THROUGH identity wiring to find the hold mux. The yosys reader does
    // not hand the latch a bare mux: CORE-ET's prim_clk_gate arrives as
    // `Sext(Get_mask(Mux(Ror(clk), 1'sb?, en|scan), [0,1)))`, and testing only
    // din's immediate master missed it entirely. resolve_phase already treats
    // Get_mask and Sext as identity wrappers for exactly this reason; this is
    // the same unwrap, bounded, and it stops at anything else.
    //
    // ONE BIT ONLY, and that restriction is not decoration. A Sext or Get_mask
    // on a WIDER latch is doing real width/sign work, and returning the value
    // from underneath it would silently drop that -- a lost top bit on a 4-bit
    // data latch. A gate ENABLE is one bit, and at one bit both wrappers really
    // are identity, so the unwrap is confined to exactly the case it was added
    // for.
    //
    // (An earlier comment here cited `abc_latch_gated`'s
    // `qg(ref=15 impl=14)` refutation as proof of this. That attribution is
    // withdrawn: the only experiment that isolated anything disabled the
    // single_edge HOLD path, and that made those tests pass. The restriction
    // rests on the argument above, not on that measurement.)
    auto probe = din;
    const bool one_bit_window = gu::bits_of(din) == 1;
    if (one_bit_window) {
      for (int hop = 0; hop < 8; ++hop) {
        const auto pn = probe.get_master_node();
        const auto po = gu::type_op_of(pn);
        if (po == Ntype_op::Get_mask) {
          // Only a window that STARTS at bit 0: the question is what drives the
          // latch's single bit, and `Get_mask(x,[5,6))` answers it with bit 5.
          const auto rng = gu::bit_range(pn);
          if (!rng || rng->first != 0) {
            break;
          }
        } else if (po != Ntype_op::Sext) {
          break;  // Sext preserves the low bits, so bit 0 survives it
        }
        const auto inner = gu::first_value_driver(pn);
        if (inner.is_invalid() || inner.is_const() || gu::is_graph_input_pin(inner)) {
          break;
        }
        probe = inner;
      }
    }
    auto mux = probe.get_master_node();
    if (gu::type_op_of(mux) == Ntype_op::Mux) {
      // IDENTICAL to the flat overload above, through the same wrapper walk
      // and the same shared classifier. These two answer the same question and
      // had drifted apart once already, so neither the wrapper walk nor the
      // don't-care spelling lives in only one of them any more.
      const auto arms = classify_mux_arms(mux, q);
      const hhds::Occurrence_pin other = open_arm_of(n, arms);
      if (arms.has_q_arm || !other.is_invalid()) {
        // Same width rule as the flat overload: when the mux was reached
        // THROUGH wrappers the arm replaces a 1-bit din, so it must be 1 bit.
        if (probe.get_class_index() != din.get_class_index() && !other.is_invalid() && gu::bits_of(other) != 1) {
          return din;
        }
        return other;
      }
    }
  }
  return din;
}

namespace {

// The SET of values a boolean control net can take while the reference clock
// `root` is held at one level and every other leaf is free: bit 0 = "can be 0",
// bit 1 = "can be nonzero". An over-approximation by construction -- any shape
// the walk does not decode is "either" -- so a caller that needs "provably 0"
// can only ever be told no by mistake, never yes.
constexpr uint8_t kAny = kCan0 | kCan1;

uint8_t flip_vals(uint8_t v) { return static_cast<uint8_t>(((v & kCan0) != 0 ? kCan1 : 0) | ((v & kCan1) != 0 ? kCan0 : 0)); }

// AND / OR over value sets. Width-safe where it matters: an AND is provably 0
// when ANY operand is (any width), but "provably nonzero" from all-nonzero
// operands holds only for a 1-bit result (`2 & 1 == 0`); an OR is provably 0
// only when ALL operands are, and nonzero when ANY is.
uint8_t and_vals(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  if ((a & kCan0) != 0 || (b & kCan0) != 0) {
    r |= kCan0;
  }
  if ((a & kCan1) != 0 && (b & kCan1) != 0) {
    r |= kCan1;
  }
  return r;
}
uint8_t or_vals(uint8_t a, uint8_t b) {
  uint8_t r = 0;
  if ((a & kCan0) != 0 && (b & kCan0) != 0) {
    r |= kCan0;
  }
  if ((a & kCan1) != 0 || (b & kCan1) != 0) {
    r |= kCan1;
  }
  return r;
}

// Is `b` the net `a`, or a copy of its logic? A mapper duplicates small gates
// to split a fanout. One-bit And/Or over matching operands, a few levels deep.
template <typename Pin>
bool same_function(const Pin& a, const Pin& b, int depth = 3) {
  if (a.is_invalid() || b.is_invalid()) {
    return false;
  }
  if (a == b) {
    return true;
  }
  if (depth == 0 || a.is_const() || b.is_const() || gu::is_graph_input_pin(a) || gu::is_graph_input_pin(b)) {
    return false;
  }
  const auto na = a.get_master_node();
  const auto nb = b.get_master_node();
  const auto op = gu::type_op_of(na);
  if (op != gu::type_op_of(nb) || (op != Ntype_op::And && op != Ntype_op::Or) || gu::real_width(a) != 1 || gu::real_width(b) != 1) {
    return false;
  }
  constexpr size_t kMaxOperands = 4;
  auto operands = [op](const auto& n) {
    std::vector<Phase_t<Pin>> out;
    for (const auto& in : gu::inp_sink_drivers(n)) {
      if (op == Ntype_op::And && const_is(in.driver, 1)) {
        continue;  // width mask
      }
      out.push_back(resolve_phase(in.driver, /*stop_at_clock_cell=*/true));
    }
    return out;
  };
  const auto oa = operands(na);
  auto ob = operands(nb);
  if (oa.empty() || oa.size() != ob.size() || oa.size() > kMaxOperands) {
    return false;
  }
  for (const auto& x : oa) {
    const auto it = std::find_if(ob.begin(), ob.end(), [&](const auto& y) { return x.inverted == y.inverted && same_function(x.net, y.net, depth - 1); });
    if (it == ob.end()) {
      return false;
    }
    ob.erase(it);
  }
  return true;
}

template <typename Pin>
// `assume`, when given, holds pins the caller conditions on being TRUE (an
// element's other gate enables: its window is open only while they all are).
// A leaf resolving to one of their nets takes that net's implied value; nothing
// else changes, so with no assumption the answer is exactly what it was.
uint8_t values_with_root(const Pin& p, const Pin& root, bool level, int depth, const std::vector<Pin>* assume) {
  if (p.is_invalid() || depth > 24) {
    return kAny;
  }
  const auto ph = resolve_phase(p, /*stop_at_clock_cell=*/true);
  auto val = [&]() -> uint8_t {
    if (ph.net.is_invalid()) {
      return kAny;
    }
    if (assume != nullptr) {
      for (const auto& a : *assume) {
        const auto ra = resolve_phase(a, /*stop_at_clock_cell=*/true);
        if (same_function(ra.net, ph.net)) {
          return ra.inverted ? kCan0 : kCan1;  // `a` is true, so its net is !inverted
        }
      }
    }
    if (same_function(ph.net, root)) {
      return level ? kCan1 : kCan0;
    }
    if (ph.net.is_const()) {
      const auto& c = gu::const_of(ph.net);
      if (c.is_just_i64()) {
        return c.to_just_i64() == 0 ? kCan0 : kCan1;
      }
      return kAny;
    }
    if (gu::is_graph_input_pin(ph.net)) {
      return kAny;
    }
    const auto n = ph.net.get_master_node();
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::And || op == Ntype_op::Or) {
      const bool is_and = op == Ntype_op::And;
      uint8_t acc = is_and ? kCan1 : kCan0;  // the operation's identity
      int n_ops = 0;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        acc = is_and ? and_vals(acc, values_with_root(in.driver, root, level, depth + 1, assume))
                     : or_vals(acc, values_with_root(in.driver, root, level, depth + 1, assume));
        ++n_ops;
      }
      if (n_ops == 0) {
        return kAny;
      }
      if (is_and && acc == kCan1 && gu::bits_of(ph.net) != 1) {
        acc |= kCan0;  // see and_vals: all-nonzero operands prove nothing wider than a bit
      }
      return acc;
    }
    // TWO EXACT PASS-THROUGHS, each width-guarded. A level question about a
    // 1-bit control is unchanged by wiring that neither moves the bit nor mixes
    // in another one, and refusing to look through such wiring is what turned a
    // textbook ICG into `clock-gate-latch-phase`. Measured on CORE-ET
    // minion_dcache_top: `prim_clk_gate` (hw/ip/tech_generic/prim_clk_gate) is
    //
    //     always @(clk_i or en_i or dft_i.scanmode)
    //       if (!clk_i) en_latch <= en_i | dft_i.scanmode;
    //     assign clk_o = clk_i & en_latch;
    //
    // i.e. open on the LOW phase of a RISING gated edge -- exactly opposite,
    // exactly what the guard wants. But the reader lowers that window as
    // `Get_mask(Mux(Ror(clk_i), c0, c1), [0,1))`. resolve_phase saw through the
    // Get_mask and then STOPPED at the Mux, which was not handled here, so the
    // window came back kAny and BOTH halves of the opposite-phase test failed.
    // The latch was never wrong-phase; its shape was unreadable.
    //
    // These rules decide nothing a wrong-phase latch could pass: each returns
    // the operand's own value set, so an actually-wrong window still yields the
    // wrong set and still fails. Anything outside the guarded shapes keeps
    // falling through to kAny below.
    //
    // Get_mask needs NO rule here: resolve_phase above already treats it (and
    // Sext) as identity wiring, so `ph.net` is never one. Only the two ops
    // resolve_phase stops at -- Ror and Mux -- have to be taught. Measured by
    // deleting each in turn against single_edge_icg_test's yosys-reader leg.
    if (op == Ntype_op::Ror) {
      // Reduce-OR of ONE bit is that bit. Wider operands genuinely reduce, so
      // they are not a pass-through and are left to kAny.
      //
      // Ror's operand is the BANKED sink "as" (graph/cell.hpp: one bank, operand
      // k at pid k), not "a". Looking "a" up resolved to pid 0 only by the
      // first-char fast path and tripped get_sink_pid's name assert in dbg.
      // Read the bank the same way the And/Or rule above does, and pass
      // through only a single one-bit operand: several operands reduce
      // together, which is not a pass-through either.
      Pin a;
      int n_ops = 0;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        a = in.driver;
        ++n_ops;
      }
      if (n_ops == 1 && !a.is_invalid() && gu::bits_of(a) == 1) {
        return values_with_root(a, root, level, depth + 1, assume);
      }
      return kAny;
    }
    if (op == Ntype_op::Mux) {
      // ONLY the two-arm form, and that restriction is load-bearing.
      //
      // A two-arm Mux is a TRUTH TEST, not an index: cgen emits
      // `if (sel) <arm1> else <arm0>` (cgen_verilog.cpp process_mux, the
      // `ordered_inp.size() == 3` branch), so "sel is 0 here" and "sel is
      // nonzero here" select the two arms exactly, whatever the selector's
      // width. That is what this rule reads, and `inp_sink_drivers` yields the
      // sinks in ascending port order, so arms[0] is the false arm.
      //
      // Three or more arms is an INDEXED case whose labels are 0..n-2 plus
      // `default: '0` whenever 2^width(sel) exceeds the arm count. So a sparse
      // indexed mux can be ZERO at a selector value no arm covers, and a union
      // over the arms alone would miss it -- three arms all equal to 1 under a
      // two-bit selector would come back "provably 1" while selector 3 yields
      // 0. Those forms return kAny instead of being analyzed; no out-of-range
      // reasoning is attempted here, so none has to be controlled for.
      const auto sel_pid = Ntype::get_sink_pid(Ntype_op::Mux, "s");
      Pin sel;
      int n_sel = 0;
      std::vector<Pin> arms;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        if (in.sink.get_port_id() == sel_pid) {
          sel = in.driver;
          ++n_sel;
        } else {
          arms.push_back(in.driver);
        }
      }
      // `inp_sink_drivers` yields one entry per operand EDGE, and pass/legalize
      // sanctions a sink with TWO drivers (a compact loop's carry-in). A
      // selector reached that way is not a single value to reason about, so it
      // is not reasoned about.
      if (sel.is_invalid() || n_sel != 1 || arms.size() != 2) {
        return kAny;
      }
      const uint8_t sv = values_with_root(sel, root, level, depth + 1, assume);
      if (sv == kCan0) {
        return values_with_root(arms[0], root, level, depth + 1, assume);
      }
      if (sv == kCan1) {
        return values_with_root(arms[1], root, level, depth + 1, assume);
      }
      return kAny;  // the selector is not decided at this level
    }

    if (op == Ntype_op::Clock_cell) {
      // `clk_ref & en`, or the active-low flavour `clk_ref | ~en`. A divider has
      // no single-level answer at all.
      if (const auto d = sink_driver_hier(n, "div"); !d.is_invalid() && !const_is(d, 1)) {
        return kAny;
      }
      const auto inv = sink_driver_hier(n, "invert");
      if (!inv.is_invalid() && !inv.is_const()) {
        return kAny;
      }
      const bool invert = !inv.is_invalid() && !inv.is_known_false();
      const auto en = sink_driver_hier(n, "en");
      uint8_t ev = en.is_invalid() ? kCan1 : values_with_root(en, root, level, depth + 1, assume);
      if (const auto optional = sink_driver_hier(n, "clock_gate_optional_enable"); !optional.is_invalid()) {
        ev = and_vals(ev, values_with_root(optional, root, level, depth + 1, assume));
      }
      const uint8_t rv = values_with_root(sink_driver_hier(n, "clk_ref"), root, level, depth + 1, assume);
      return invert ? or_vals(rv, flip_vals(ev)) : and_vals(rv, ev);
    }
    return kAny;
  }();
  return ph.inverted ? flip_vals(val) : val;
}

// The set of values of a latch's WINDOW (1 = transparent) with `root` at `level`.
template <typename Node, typename Pin>
uint8_t latch_window_at(const Node& latch, const Pin& root, bool level, const std::vector<Pin>* assume = nullptr) {
  if (latch.is_invalid() || root.is_invalid() || gu::type_op_of(latch) != Ntype_op::Latch) {
    return kAny;
  }
  const auto en = sink_driver_hier(latch, "enable");
  if (en.is_invalid()) {
    return kCan1;  // no enable: permanently transparent
  }
  uint8_t win = values_with_root(en, root, level, 0, assume);
  if (sink_driver_hier(latch, "posclk").is_known_false()) {
    win = flip_vals(win);  // active-LOW enable: the window is open while it is 0
  }
  return win;
}

// A term of a conjunction, with its polarity.
template <typename Pin>
struct Conjunct {
  Pin net;
  bool inverted = false;
  bool operator==(const Conjunct& o) const { return inverted == o.inverted && net == o.net; }
};

// The terms whose conjunction is `p`: every net on the way (an And's own output
// included, so a caller can ask for the And itself) and every leaf. `leaves`
// receives the leaves only. Only a one-bit And is opened: a wide one can be 0
// with no term 0. False when a cone is too large to list.
template <typename Pin>
bool collect_conjuncts(const Pin& p, std::vector<Conjunct<Pin>>& nets, std::vector<Conjunct<Pin>>* leaves) {
  constexpr size_t kMaxTerms = 64;
  std::vector<Pin> work{p};
  while (!work.empty()) {
    const auto r = resolve_phase(work.back(), /*stop_at_clock_cell=*/true);
    work.pop_back();
    if (r.net.is_invalid()) {
      return false;
    }
    if (r.net.is_const() && !r.inverted && const_is(r.net, 1)) {
      continue;
    }
    const Conjunct<Pin> term{r.net, r.inverted};
    if (std::find(nets.begin(), nets.end(), term) != nets.end()) {
      continue;
    }
    if (nets.size() >= kMaxTerms) {
      return false;
    }
    nets.push_back(term);
    const bool opens = !r.inverted && !r.net.is_const() && !gu::is_graph_input_pin(r.net)
                       && gu::type_op_of(r.net.get_master_node()) == Ntype_op::And && gu::real_width(r.net) == 1;
    if (!opens) {
      if (leaves != nullptr) {
        leaves->push_back(term);
      }
      continue;
    }
    for (const auto& in : gu::inp_sink_drivers(r.net.get_master_node())) {
      work.push_back(in.driver);
    }
  }
  return true;
}

// Window `!G` -- or `!G & rest`, a gate-complement window with data enables --
// for a gate output G, and every reader of Q masked by G itself. See the header.
template <typename Node, typename Pin>
bool gated_latch_masked_off_impl(const Node& latch, const std::function<bool(const Node&)>& comb_cell) {
  if (latch.is_invalid() || gu::type_op_of(latch) != Ntype_op::Latch) {
    return false;
  }
  const auto en = sink_driver_hier(latch, "enable");
  if (en.is_invalid()) {
    return false;
  }
  const auto cr = resolve_phase(en, /*stop_at_clock_cell=*/true);
  const bool active_lo = sink_driver_hier(latch, "posclk").is_known_false();
  if (cr.net.is_invalid() || cr.net.is_const() || gu::is_graph_input_pin(cr.net)) {
    return false;
  }
  const auto is_gate = [](const Pin& p) {
    if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
      return false;
    }
    const auto op = gu::type_op_of(p.get_master_node());
    return op == Ntype_op::And || op == Ntype_op::Clock_cell;
  };
  Pin g;
  if (cr.inverted != active_lo) {
    g = cr.net;  // the window IS `!G`
  } else if (gu::type_op_of(cr.net.get_master_node()) == Ntype_op::And) {
    // `!G & rest` (B08's `if (!clock && mpcnd_en_2p)` on the gated clock): gated
    // off, the window is `rest`, so it may stay open -- the same question,
    // answered by the same masking. Exactly ONE operand may be an inverted gate.
    for (const auto& in : gu::inp_sink_drivers(cr.net.get_master_node())) {
      const auto r = resolve_phase(in.driver, /*stop_at_clock_cell=*/true);
      if (r.inverted && is_gate(r.net)) {
        if (!g.is_invalid()) {
          return false;  // two gate complements: not one gate's window
        }
        g = r.net;
      }
    }
  }
  if (!is_gate(g)) {
    return false;  // the window is not `!G` (or `!G & rest`) for an internal gate net G
  }
  const Pin q = latch.get_driver_pin(0);
  const auto en_pid = Ntype::get_sink_pid(Ntype_op::Clock_cell, "en");
  const auto din_pid = Ntype::get_sink_pid(Ntype_op::Flop, "din");
  const auto fen_pid = Ntype::get_sink_pid(Ntype_op::Flop, "enable");
  // The terms of G. An And that has all of them is 0 whenever G is: a mapper
  // folds `G & Q` with `G = clk & L` into one `clk & L & Q` cell.
  std::vector<Conjunct<Pin>> g_nets;
  std::vector<Conjunct<Pin>> g_leaves;
  if (!collect_conjuncts(g, g_nets, &g_leaves)) {
    g_leaves.clear();
  }
  // A reader is MASKED when its value cannot depend on the latch while G is low.
  // `sink` is one edge out of Q, or out of the combinational cone Q feeds.
  auto masked_sink = [&](const Pin& from, const auto& sink) -> int {  // 1 masked, 0 not, -1 walk on
    const auto sn = sink.get_master_node();
    const auto op = gu::type_op_of(sn);
    if (op == Ntype_op::And) {
      for (const auto& in : gu::inp_sink_drivers(sn)) {
        if (in.driver == from) {
          continue;
        }
        const auto r = resolve_phase(in.driver, /*stop_at_clock_cell=*/true);
        if (!r.inverted && r.net == g) {
          return 1;
        }
      }
      if (!g_leaves.empty()) {
        std::vector<Conjunct<Pin>> terms;
        if (collect_conjuncts(sn.get_driver_pin(0), terms, static_cast<std::vector<Conjunct<Pin>>*>(nullptr))
            && std::all_of(g_leaves.begin(), g_leaves.end(), [&](const auto& t) { return std::find(terms.begin(), terms.end(), t) != terms.end(); })) {
          return 1;
        }
      }
      return -1;  // an And without G is ordinary logic: follow it
    }
    if (op == Ntype_op::Clock_cell) {
      if (sink.get_port_id() != en_pid && sink.get_port_id() != Ntype::clock_gate_optional_enable_pid) {
        return 0;
      }
      const auto inv = sink_driver_hier(sn, "invert");
      const auto d = sink_driver_hier(sn, "div");
      const auto r = resolve_phase(sink_driver_hier(sn, "clk_ref"), /*stop_at_clock_cell=*/true);
      return (inv.is_invalid() || inv.is_known_false()) && (d.is_invalid() || const_is(d, 1)) && !r.inverted && r.net == g ? 1 : 0;
    }
    if (op == Ntype_op::Flop) {
      // A FLOP ON G's FALLING EDGE, read through its din or enable. G does not
      // fall while gated off, so the flop does not sample then; and when it
      // does, the latch has been shut since G rose, so it reads the value
      // captured at that rise -- exactly what commit-at-closing-edge holds.
      // minion's preview register file reads its `!(clk & en)` latch this way
      // (`always_ff @(negedge rf_clk_i) if (wr_data_en_1p_q) ...`, CORE-ET B01).
      // A flop on G's RISING edge samples as the latch closes: that is the
      // same-edge reader hazard, not a masked read, so it is not accepted here.
      const auto pid = sink.get_port_id();
      if (pid != din_pid && pid != fen_pid) {
        return 0;
      }
      const auto r = resolve_phase(sink_driver_hier(sn, "clock_pin"), /*stop_at_clock_cell=*/true);
      const bool falling = r.inverted != sink_driver_hier(sn, "posclk").is_known_false();
      return !r.net.is_invalid() && r.net == g && falling ? 1 : 0;
    }
    if (op == Ntype_op::Latch) {
      // A LATCH SHUT WHENEVER G IS LOW (the next master/slave stage on the
      // gated clock, `if (clock && en) x = f(q)`): it reads nothing while
      // gated off, and when G rises it opens on what this latch captured.
      const auto pid = sink.get_port_id();
      if (pid != din_pid && pid != fen_pid) {
        return 0;
      }
      return latch_window_at(sn, g, /*level=*/false) == kCan0 ? 1 : 0;
    }
    if (op == Ntype_op::Sub && comb_cell && !gu::is_graph_output_pin(sink) && comb_cell(sn)) {
      return -1;  // a purely combinational cell (a mapped netlist's gate): walk through it
    }
    if (op == Ntype_op::Fflop || op == Ntype_op::Memory || op == Ntype_op::Sub || gu::is_graph_output_pin(sink)) {
      return 0;  // state, an instance or a primary output observes Q directly
    }
    return -1;  // combinational: what it computes is masked iff all its readers are
  };
  // Every path out of Q must end in a masked reader. Bound unique combinational
  // nodes, not reconvergent paths. The occurrence key includes the instance path:
  // two instances of one definition can have different readers.
  const auto node_key = [](const Node& node) {
    if constexpr (std::is_same_v<Node, hhds::Node_class>) {
      return node.get_class_index();
    } else {
      return node.get_occurrence_index();
    }
  };
  // A mapped netlist spells the reader cone in one-bit cells: minion's
  // multiplier operand latch (mpcnd_1p) feeds a Booth/Wallace array of well
  // over 4096 gates before its falling-edge flops. The walk is linear in the
  // cone, so the bound only guards against runaway cost.
  constexpr int kMaxCone = 1 << 17;
  std::vector<Pin> work{q};
  absl::flat_hash_set<decltype(node_key(latch))> seen;
  int visits = 0;
  while (!work.empty()) {
    const Pin from = work.back();
    work.pop_back();
    for (const auto& e : from.out_edges()) {
      const int m = masked_sink(from, e.sink);
      if (m == 1) {
        continue;
      }
      if (m == 0) {
        return false;
      }
      const auto sn = e.sink.get_master_node();
      if (!seen.insert(node_key(sn)).second) {
        continue;
      }
      if (++visits > kMaxCone) {
        return false;
      }
      for (const auto& dp : sn.out_sorted_pins()) {
        work.push_back(dp);
      }
    }
  }
  return true;
}

}  // namespace

bool gated_latch_masked_off(const hhds::Node_class& latch) { return gated_latch_masked_off_impl<hhds::Node_class, hhds::Pin_class>(latch, {}); }

bool gated_latch_masked_off(const hhds::Occurrence_node& latch, const std::function<bool(const hhds::Occurrence_node&)>& comb_cell) {
  return gated_latch_masked_off_impl<hhds::Occurrence_node, hhds::Occurrence_pin>(latch, comb_cell);
}

bool gated_latch_closed_at(const hhds::Node_class& latch, const hhds::Pin_class& root, bool closed_level) {
  return latch_window_at(latch, root, closed_level) == kCan0;
}

bool gated_latch_closed_at(const hhds::Occurrence_node& latch, const hhds::Occurrence_pin& root, bool closed_level) {
  return latch_window_at(latch, root, closed_level) == kCan0;
}

bool gated_latch_closed_assuming(const hhds::Node_class& latch, const hhds::Pin_class& root, bool closed_level,
                                 const std::vector<hhds::Pin_class>& assume_true) {
  return latch_window_at(latch, root, closed_level, &assume_true) == kCan0;
}

bool latch_open_at(const hhds::Node_class& latch, const hhds::Pin_class& root, bool level) { return latch_window_at(latch, root, level) == kCan1; }

bool latch_open_assuming(const hhds::Node_class& latch, const hhds::Pin_class& root, bool level, const std::vector<hhds::Pin_class>& assume_true) {
  return latch_window_at(latch, root, level, &assume_true) == kCan1;
}

namespace {

[[nodiscard]] bool const_true(const hhds::Pin_class& p) { return p.is_known_true(); }

[[nodiscard]] Reset_expr make_reset_const(bool level) {
  Reset_expr e;
  e.kind = Reset_expr::Kind::Const;
  e.value = level;
  return e;
}

[[nodiscard]] Reset_expr make_reset_port(uint32_t pid, bool active_low) {
  Reset_expr e;
  e.kind = Reset_expr::Kind::Port;
  e.value = active_low;
  e.port_id = pid;
  return e;
}

[[nodiscard]] Reset_expr make_reset_combine(Reset_expr::Kind op, std::vector<Reset_expr> items) {
  const bool absorbing = (op == Reset_expr::Kind::Or);
  std::vector<Reset_expr> flat;
  for (auto& item : items) {
    if (item.kind == Reset_expr::Kind::Const) {
      if (item.value == absorbing) {
        return make_reset_const(absorbing);
      }
      continue;  // identity element (false for Or, true for And)
    }
    if (item.kind == op) {
      for (auto& sub : item.children) {
        flat.push_back(std::move(sub));
      }
    } else {
      flat.push_back(std::move(item));
    }
  }
  std::sort(flat.begin(), flat.end());
  flat.erase(std::unique(flat.begin(), flat.end()), flat.end());
  if (flat.empty()) {
    return make_reset_const(!absorbing);
  }
  if (flat.size() == 1) {
    return std::move(flat.front());
  }
  Reset_expr e;
  e.kind = op;
  e.children = std::move(flat);
  return e;
}

// Exact complement (De Morgan): flips constants and port polarity, swaps And/Or.
[[nodiscard]] Reset_expr negate_reset_expr(const Reset_expr& expr) {
  if (expr.kind == Reset_expr::Kind::Const) {
    return make_reset_const(!expr.value);
  }
  if (expr.kind == Reset_expr::Kind::Port) {
    return make_reset_port(expr.port_id, !expr.value);
  }
  std::vector<Reset_expr> children;
  children.reserve(expr.children.size());
  for (const auto& c : expr.children) {
    children.push_back(negate_reset_expr(c));
  }
  return make_reset_combine(expr.kind == Reset_expr::Kind::Or ? Reset_expr::Kind::And : Reset_expr::Kind::Or, std::move(children));
}

// Reduce a synchronous reset driver cone to a canonical active-high Reset_expr
// over the definition's declared input ports (applying De Morgan when
// active_low). Supports single ports, inversions, constants, And/Or cones
// (e.g. `rst or flush`, `!rst_n or sw_rst`, `rst and HAS_RST`), and 1-bit Mux
// specializations.
[[nodiscard]] std::optional<Reset_expr> reset_expr_of(const hhds::Pin_class& driver, bool active_low, int depth = 0) {
  if (driver.is_invalid() || depth > 16) {
    return std::nullopt;
  }
  if (driver.is_known_false()) {
    return make_reset_const(active_low);
  }
  if (driver.is_known_true()) {
    return make_reset_const(!active_low);
  }
  if (driver.is_const()) {
    return std::nullopt;
  }
  if (gu::is_graph_input_pin(driver)) {
    return make_reset_port(static_cast<uint32_t>(driver.get_port_id()), active_low);
  }

  const auto n = driver.get_master_node();
  const auto op = gu::type_op_of(n);
  if (op == Ntype_op::Ror) {
    for (auto sink : n.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        return reset_expr_of(drv, active_low, depth + 1);
      }
    }
    return std::nullopt;
  }
  if (op == Ntype_op::Get_mask || op == Ntype_op::Sext) {
    auto a = gu::first_value_driver(n);
    if (!a.is_invalid() && (gu::bits_of(a) <= 1 || gu::type_op_of(a.get_master_node()) == Ntype_op::Not)) {
      return reset_expr_of(a, active_low, depth + 1);
    }
    return std::nullopt;
  }
  if (op == Ntype_op::Not) {
    for (auto sink : n.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        if (gu::bits_of(drv) <= 1) {
          return reset_expr_of(drv, !active_low, depth + 1);
        }
      }
    }
    return std::nullopt;
  }
  if (op == Ntype_op::Xor) {
    hhds::Pin_class val, cst;
    int cnt = 0;
    for (const auto& in : gu::inp_sink_drivers(n)) {
      ++cnt;
      if (in.driver.is_const()) {
        if (!cst.is_invalid()) {
          cnt = 99;
          break;
        }
        cst = in.driver;
      } else {
        if (!val.is_invalid()) {
          cnt = 99;
          break;
        }
        val = in.driver;
      }
    }
    if (cnt == 2 && !val.is_invalid() && !cst.is_invalid() && gu::bits_of(val) <= 1) {
      if (const_is(cst, 1)) {
        return reset_expr_of(val, !active_low, depth + 1);
      }
      if (const_is(cst, 0)) {
        return reset_expr_of(val, active_low, depth + 1);
      }
    }
  }
  if (op == Ntype_op::EQ) {
    std::vector<hhds::Pin_class> ins;
    for (auto sink : n.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        ins.push_back(drv);
      }
    }
    if (ins.size() == 2) {
      if (ins[0].is_known_false()) {
        return reset_expr_of(ins[1], !active_low, depth + 1);
      }
      if (ins[1].is_known_false()) {
        return reset_expr_of(ins[0], !active_low, depth + 1);
      }
    }
  }
  if (op == Ntype_op::And || op == Ntype_op::Or) {
    if (op == Ntype_op::And) {
      // Check for 1-bit mask wrapper `And(x, 1)` where `x` is 1-bit or `Not(1-bit)`,
      // and guard multi-input bitwise `And` to 1-bit operands so multi-bit masking isn't
      // conflated with logical `&&`.
      hhds::Pin_class val;
      bool masked = false;
      int cnt = 0;
      bool all_1bit = true;
      for (const auto& in : gu::inp_sink_drivers(n)) {
        ++cnt;
        if (const_is(in.driver, 1) || const_is(in.driver, -1)) {
          masked = true;
        } else {
          val = in.driver;
          if (!in.driver.is_const() && gu::bits_of(in.driver) > 1) {
            all_1bit = false;
          }
        }
      }
      if (cnt == 2 && masked && !val.is_invalid() && (gu::bits_of(val) <= 1 || gu::type_op_of(val.get_master_node()) == Ntype_op::Not)) {
        return reset_expr_of(val, active_low, depth + 1);
      }
      if (!all_1bit) {
        return std::nullopt;
      }
    }
    const Reset_expr::Kind target_op = ((op == Ntype_op::Or) != active_low) ? Reset_expr::Kind::Or : Reset_expr::Kind::And;
    const bool absorbing = (target_op == Reset_expr::Kind::Or);
    std::vector<Reset_expr> children;
    bool unresolved = false;
    for (auto sink : n.inp_sorted_pins()) {
      for (auto drv : sink.get_driver_pins()) {
        auto sub = reset_expr_of(drv, active_low, depth + 1);
        if (!sub) {
          unresolved = true;
          continue;
        }
        if (sub->kind == Reset_expr::Kind::Const && sub->value == absorbing) {
          return make_reset_const(absorbing);  // short-circuit even with opaque sibling (e.g. `rst and false`)
        }
        children.push_back(std::move(*sub));
      }
    }
    if (unresolved || children.empty()) {
      return std::nullopt;
    }
    return make_reset_combine(target_op, std::move(children));
  }
  if (op == Ntype_op::Mux) {
    // Only the 2-way, 1-bit-select form: a wider Mux selects among more than
    // two arms (pid 3+), which reading pids 1/2 alone would silently drop.
    hhds::Pin_class sel, f_arm, t_arm;
    bool extra = false;
    for (auto sink : n.inp_sorted_pins()) {
      const auto pid = sink.get_port_id();
      if (pid == 0) {
        sel = sink.get_driver_pin();
      } else if (pid == 1) {
        f_arm = sink.get_driver_pin();
      } else if (pid == 2) {
        t_arm = sink.get_driver_pin();
      } else {
        extra = true;
      }
    }
    if (!extra && !sel.is_invalid() && !f_arm.is_invalid() && !t_arm.is_invalid() && gu::bits_of(sel) <= 1) {
      // One walk of the select: its negation is exact (De Morgan), and a second
      // walk would make nested mux selects exponential in the depth bound.
      auto s_pos = reset_expr_of(sel, false, depth + 1);
      auto f_e = s_pos ? reset_expr_of(f_arm, active_low, depth + 1) : std::nullopt;
      auto t_e = f_e ? reset_expr_of(t_arm, active_low, depth + 1) : std::nullopt;
      if (s_pos && f_e && t_e) {
        auto s_neg = negate_reset_expr(*s_pos);
        auto lhs = make_reset_combine(Reset_expr::Kind::And, {std::move(*s_pos), std::move(*t_e)});
        auto rhs = make_reset_combine(Reset_expr::Kind::And, {std::move(s_neg), std::move(*f_e)});
        return make_reset_combine(Reset_expr::Kind::Or, {std::move(lhs), std::move(rhs)});
      }
    }
  }
  // Fallback for transparent bit-slice / xor-with-1 cones that control_root handles.
  const auto root = control_root(driver);
  if (!root.net.is_invalid() && gu::is_graph_input_pin(root.net)) {
    return make_reset_port(static_cast<uint32_t>(root.net.get_port_id()), active_low != root.inverted);
  }
  return std::nullopt;
}

[[nodiscard]] std::optional<Reset_expr> subst_reset_expr(const Reset_expr& expr, const std::function<hhds::Pin_class(uint32_t)>& binding, int depth = 0) {
  if (depth > 16) {
    return std::nullopt;
  }
  if (expr.kind == Reset_expr::Kind::Const) {
    return expr;
  }
  if (expr.kind == Reset_expr::Kind::Port) {
    const auto pin = binding(expr.port_id);
    if (pin.is_invalid()) {
      return std::nullopt;
    }
    return reset_expr_of(pin, expr.value, 0);
  }
  const bool absorbing = (expr.kind == Reset_expr::Kind::Or);
  std::vector<Reset_expr> children;
  children.reserve(expr.children.size());
  bool unresolved = false;
  for (const auto& c : expr.children) {
    auto sub = subst_reset_expr(c, binding, depth + 1);
    if (!sub) {
      unresolved = true;
      continue;
    }
    if (sub->kind == Reset_expr::Kind::Const && sub->value == absorbing) {
      return make_reset_const(absorbing);
    }
    children.push_back(std::move(*sub));
  }
  if (unresolved) {
    return std::nullopt;
  }
  return make_reset_combine(expr.kind, std::move(children));
}

void collect_reset_ports(const Reset_expr& expr, std::vector<uint32_t>& out) {
  if (expr.kind == Reset_expr::Kind::Port) {
    out.push_back(expr.port_id);
    return;
  }
  for (const auto& c : expr.children) {
    collect_reset_ports(c, out);
  }
}

}  // namespace

const Clock_input_ports& clock_input_interface(const std::shared_ptr<hhds::Graph>& def, Clock_port_cache& cache) {
  // A subtree the walk cannot enter -- a body-less black box, or one whose walk
  // is already in flight (mutual instantiation) -- is NOT an analyzed-empty
  // one. Reporting it complete lets a caller gate nothing and call it success.
  static const Clock_input_ports unknown{{}, {}, /*complete=*/false, /*resets_complete=*/false};
  if (!def) {
    return unknown;
  }
  if (auto it = cache.clock_memo.find(def.get()); it != cache.clock_memo.end()) {
    return it->second;
  }
  if (!cache.clock_busy.insert(def.get()).second) {
    return unknown;
  }

  Clock_input_ports result;
  const Design_clocks clocks(def.get(), /*hier=*/false);
  std::function<std::optional<uint32_t>(const hhds::Pin_class&, int)> root_port;
  root_port = [&](const hhds::Pin_class& driver, int depth) -> std::optional<uint32_t> {
    if (driver.is_invalid() || depth > 16) {
      return std::nullopt;
    }
    hhds::Pin_class root = driver;
    if (auto cone = clock_op_of(driver, clocks); cone && !cone->clock.is_invalid()) {
      root = cone->clock;
    } else {
      root = control_root(driver).net;
    }
    if (!root.is_invalid() && gu::is_graph_input_pin(root)) {
      return static_cast<uint32_t>(root.get_port_id());
    }

    // A Pyrope `wire x = nil; x = source` is represented as an Or reduction.
    // Once nil/constant arms disappear it has one live operand and is an
    // identity wrapper. Clock-interface discovery must see through it before
    // deciding whether the source is a declared port or an instantiated ICG.
    if (!root.is_invalid() && !root.is_const() && !gu::is_graph_input_pin(root)) {
      const auto aggregate = root.get_master_node();
      if (gu::type_op_of(aggregate) == Ntype_op::Or) {
        hhds::Pin_class only;
        int live_inputs = 0;
        for (auto sink : aggregate.inp_sorted_pins()) {  // read-only walk
          auto drv = sink.get_driver_pin();
          if (drv.is_invalid() || drv.is_const()) {
            continue;
          }
          only = drv;
          ++live_inputs;
        }
        if (live_inputs == 1) {
          return root_port(only, depth + 1);
        }
      }
    }

    // A clock gate may still be an ordinary Sub at this pre-emission seam.
    // State in one child then receives the output of a sibling ICG, and the
    // local cone walk necessarily stops at the instance boundary.  Decode the
    // strict ICG definition and continue from its bound reference-clock input;
    // its enable is timing control, not the clock root.  This is the same
    // structural match materialize_clock_cells uses later, but read-only here
    // so activation analysis does not depend on graph rewrite order.
    const auto rn = root.is_invalid() || root.is_const() || gu::is_graph_input_pin(root) ? hhds::Node_class{} : root.get_master_node();
    if (!rn.is_invalid() && gu::type_op_of(rn) == Ntype_op::Sub) {
      auto gate_def = rn.get_subnode_graph();
      auto gate_io = rn.get_subnode_io();
      auto gate = match_icg_def(gate_def.get());
      if (gate && gate_io && root.get_port_id() == gate->out.get_port_id()) {
        uint32_t clock_pid = 0;
        bool found_pid = false;
        for (const auto& decl : gate_io->get_input_pin_decls()) {
          if (decl.name == gu::pin_name_of(gate->clk_in)) {
            clock_pid = static_cast<uint32_t>(decl.port_id);
            found_pid = true;
            break;
          }
        }
        if (found_pid) {
          for (auto sink : rn.inp_sorted_pins()) {  // read-only walk
            if (static_cast<uint32_t>(sink.get_port_id()) == clock_pid) {
              return root_port(sink.get_driver_pin(), depth + 1);
            }
          }
        }
      }
    }
    return std::nullopt;
  };

  // A clock cone that is PRESENT but does not reduce to a declared input is an
  // unresolved analysis, exactly as on the reset side. A state element with no
  // clock_pin driver at all is not: it commits on the module's implicit clock,
  // so there is no port to name and nothing was lost.
  const auto add_reset_expr = [&](uint32_t pid, Reset_expr expr) {
    if (expr.kind == Reset_expr::Kind::Const && !expr.value) {
      return;  // constant-inactive reset can never assert
    }
    auto& resets = result.resets[pid];
    if (std::find(resets.begin(), resets.end(), expr) == resets.end()) {
      resets.push_back(std::move(expr));
    }
  };
  const auto add_clock = [&](const hhds::Pin_class& driver, const hhds::Pin_class& reset, bool active_low) {
    if (driver.is_invalid()) {
      return;
    }
    if (auto pid = root_port(driver, 0)) {
      result.ports.insert(*pid);
      if (!reset.is_invalid()) {
        if (auto expr = reset_expr_of(reset, active_low)) {
          add_reset_expr(*pid, std::move(*expr));
        } else {
          result.resets_complete = false;
        }
      }
    } else {
      result.complete = false;
    }
  };

  const auto add_clear_term = [&](Reset_expr expr) {
    std::vector<Reset_expr> terms;
    if (expr.kind == Reset_expr::Kind::Or) {
      terms = std::move(expr.children);
    } else if (expr.kind != Reset_expr::Kind::Const) {
      terms.push_back(std::move(expr));
    }
    for (auto& t : terms) {
      result.clear_terms.push_back(std::move(t));  // sorted + deduplicated once below
    }
  };

  for (auto n : def->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Or) {
      // upass.tolg routes every clear through one marker Or per
      // unit whose driver pin is named `__clear_sync…`; its cone is a clear
      // term, which lets the gate below accept a domain mixing reset and
      // reset|clear (or clear-only) state.
      const auto out = n.get_driver_pin(0);
      if (!out.is_invalid() && gu::pin_name_of(out).starts_with("__clear_sync")) {
        if (auto expr = reset_expr_of(out, false)) {
          add_clear_term(std::move(*expr));
        }
      }
      continue;
    }
    if (op == Ntype_op::Memory) {
      // Memory.reset is active high after port lowering.
      const auto reset = gu::get_driver_of_sink_name(n, "reset");
      gu::for_each_memory_clock_driver(n, [&](const auto& clock) { add_clock(clock, reset, false); });
      continue;
    }
    // A latch's gate IS its enable: `clock_pin` (pid 2) is RESERVED and tolg
    // refuses to drive it, so `add_clock` sees an invalid driver and the latch
    // contributes no port. It is deliberately NOT reported as incomplete: a
    // conditionally-called latch-only callee is a supported, tested shape
    // (tests/equiv/conditional_latch_call), and refusing it here would reject
    // it outright. Withholding the activation from a latch needs its ENABLE
    // gated rather than a clock port, which this walk does not model.
    // An async reset lands regardless of the clock gate (in both RTL and
    // lnast_llvm), so it must not require reopening the shared clock.
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
      const bool is_async = (op != Ntype_op::Latch) && const_true(gu::get_driver_of_sink_name(n, "async"));
      // An async register's CLEAR stays synchronous,
      // lowered by upass.tolg as `din = sel ? reset value : din` whose select
      // is a marker pin named `__clear_sync…`. That synchronous load needs the
      // clock edge, so it reopens the gate exactly like a synchronous reset.
      hhds::Pin_class sync_clear;
      if (is_async) {
        const auto din = gu::get_driver_of_sink_name(n, "din");
        if (!din.is_invalid() && !din.is_const() && !gu::is_graph_input_pin(din) && gu::type_op_of(din.get_master_node()) == Ntype_op::Mux) {
          for (auto sink : din.get_master_node().inp_sorted_pins()) {  // read-only walk
            if (sink.get_port_id() == 0) {
              const auto sel = sink.get_driver_pin();
              if (!sel.is_invalid() && !sel.is_const() && gu::pin_name_of(sel).starts_with("__clear_sync")) {
                sync_clear = sel;
              }
              break;
            }
          }
        }
      }
      add_clock(gu::get_driver_of_sink_name(n, "clock_pin"), is_async ? sync_clear : gu::get_driver_of_sink_name(n, "reset_pin"),
                !is_async && const_true(gu::get_driver_of_sink_name(n, "negreset")));
      continue;
    }
    if (op != Ntype_op::Sub) {
      continue;
    }
    // `lgassert` and `fproperty` are recognized PRIMITIVES: tolg materializes
    // them with `create_io` and NO graph body, and they hold no state. Reading
    // that null body as an unwalkable subtree makes every conditionally-called
    // module that contains an assert or a runtime range select `a#[lo..=hi]`
    // report INCOMPLETE -- and a refused instance is then left UNGATED. Same
    // exemption pass_single_edge and the LEC box scan already apply.
    if (gu::is_property_marker(n)) {  // by name too: a loaded `lg:` may lose the primitive's binding
      continue;
    }
    const auto child_graph = n.get_subnode_graph();
    const auto& child = clock_input_interface(child_graph, cache);
    result.complete = result.complete && child.complete;
    result.resets_complete = result.resets_complete && child.resets_complete;
    const auto binding = [&](uint32_t pid) -> hhds::Pin_class {
      for (auto sink : n.inp_sorted_pins()) {
        if (static_cast<uint32_t>(sink.get_port_id()) == pid) {
          return sink.get_driver_pin();
        }
      }
      return {};
    };
    for (const auto cp : child.ports) {
      const auto clock = binding(cp);
      if (clock.is_invalid()) {
        result.complete = false;
        continue;
      }
      const auto pid = root_port(clock, 0);
      if (!pid) {
        result.complete = false;
        continue;
      }
      result.ports.insert(*pid);
      if (const auto domain = child.resets.find(cp); domain != child.resets.end()) {
        for (const auto& rexpr : domain->second) {
          if (auto mapped = subst_reset_expr(rexpr, binding)) {
            add_reset_expr(*pid, std::move(*mapped));
          } else {
            result.resets_complete = false;
          }
        }
      }
    }
    for (const auto& cterm : child.clear_terms) {
      if (auto mapped = subst_reset_expr(cterm, binding)) {
        add_clear_term(std::move(*mapped));
      }
    }
  }
  std::sort(result.clear_terms.begin(), result.clear_terms.end());
  result.clear_terms.erase(std::unique(result.clear_terms.begin(), result.clear_terms.end()), result.clear_terms.end());

  cache.clock_busy.erase(def.get());
  return cache.clock_memo.emplace(def.get(), std::move(result)).first->second;
}

const absl::flat_hash_set<uint32_t>& clock_input_ports(const std::shared_ptr<hhds::Graph>& def, Clock_port_cache& cache) {
  return clock_input_interface(def, cache).ports;
}

namespace {
int inline_clock_gate_round(hhds::Graph* g, std::string_view from_pass, const std::function<bool(const hhds::Graph*)>& is_boxed) {
  absl::flat_hash_set<hhds::Class_index> clock_drivers;
  // Mark every node on the short identity path back to the cell that produced
  // a clock. Activation gating may already have interposed a Clock_cell; hop
  // through its clk_ref so the design's own ICG instance remains visible.
  const auto mark_clock_net = [&](hhds::Pin_class d) {
    for (int hops = 0; hops < 16 && !d.is_invalid(); ++hops) {
      if (gu::is_graph_input_pin(d) || d.is_const()) {
        break;
      }
      auto dn = d.get_master_node();
      const auto op = gu::type_op_of(dn);
      clock_drivers.insert(dn.get_class_index());
      if (op == Ntype_op::Clock_cell) {
        d = gu::get_driver_of_sink_name(dn, "clk_ref");
        continue;
      }
      if (op != Ntype_op::Get_mask && op != Ntype_op::Sext) {
        break;
      }
      d = gu::first_value_driver(dn);
    }
  };

  // 1. Collect the nets that drive local state.
  for (auto n : g->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Memory) {
      gu::for_each_memory_clock_driver(n, mark_clock_net);
      continue;
    }
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
      mark_clock_net(gu::get_driver_of_sink_name(n, "clock_pin"));
    }
  }
  // ...AND the pins that drive a CHILD's clock PORT. A gate whose output crosses
  // into a sub-instance is just as much a clock driver as one wired to a local
  // flop — it is simply one definition away — and collecting only the local case
  // left minion's whole vpu/txfma cone with an unfoldable gate.
  Clock_port_cache port_cache;
  for (auto n : g->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    const auto child_graph = n.get_subnode_graph();
    const auto& clk_pids = clock_input_ports(child_graph, port_cache);
    if (clk_pids.empty()) {
      continue;
    }
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      if (clk_pids.contains(static_cast<uint32_t>(sink.get_port_id()))) {
        mark_clock_net(sink.get_driver_pin());
      }
    }
  }
  if (clock_drivers.empty()) {
    return 0;
  }
  // 2. An instance is a clock-gate cell when one of its outputs is in that set
  //    AND its def holds a Latch. Both halves matter: "drives a clock" alone
  //    would inline an ordinary clock buffer or PLL wrapper for no reason, and
  //    "contains a latch" alone would inline half the design.
  std::vector<hhds::Node_class> cells;
  for (auto n : g->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub) {
      continue;
    }
    auto def = n.get_subnode_graph();
    if (!def) {
      continue;  // body-less blackbox: nothing to inline
    }
    if (!clock_drivers.contains(n.get_class_index())) {
      continue;
    }
    // A def the caller BLACKBOXED stays a blackbox. Inlining it would compare
    // internals the caller declared out of scope -- see the header: minion's
    // trusted `prim_clk_gate` holds an unreset enable latch the two front-ends
    // default differently, so comparing it manufactures a refutation.
    if (is_boxed && is_boxed(def.get())) {
      continue;
    }
    // A gate cell is recognized either by holding the enable LATCH (the real
    // ICG, prim_clk_gate) or by being entirely STATE-FREE. The second arm
    // matters because a plain `assign clk_o = clk_i & en;` wrapper is a clock
    // gate too, and refusing it left the flop it clocks with an unfoldable
    // "derived clock" for want of a latch nobody wrote. Inlining a state-free
    // callee cannot change state identity — the whole reason the latch test was
    // conservative — so the added arm carries none of that risk.
    bool has_latch = false;
    bool state_free = true;
    for (auto dn : def->body().nodes()) {
      const auto dop = gu::type_op_of(dn);
      if (dop == Ntype_op::Latch) {
        has_latch = true;
      }
      if (dop == Ntype_op::Latch || dop == Ntype_op::Flop || dop == Ntype_op::Fflop || dop == Ntype_op::Memory || dop == Ntype_op::Sub) {
        state_free = false;  // a nested Sub is opaque here: treat it as state
      }
    }
    if (has_latch || state_free) {
      cells.push_back(n);
    }
  }
  int done = 0;
  for (const auto& c : cells) {  // never mutate while iterating fast_class
    const bool ok = gu::inline_sub_instance(g, c, from_pass);
    if (livehd::debug::env<"LHD_SIM_CLK_DEBUG">() != nullptr) {
      std::fprintf(stderr, "[icgdbg] %s: inline cell %s -> %s\n", std::string{g->get_name()}.c_str(), gu::debug_name(c).c_str(), ok ? "ok" : "FAILED");
    }
    if (ok) {
      ++done;
    }
  }
  return done;
}
}  // namespace

// A gate can sit behind a state-free clock cell, such as the buffer a mapper puts where a gated
// clock enters a region. Only inlining that cell shows the gate as the clock's driver, so repeat
// until a round finds no cell. The bound is a runaway guard, as for a gate chain.
int inline_clock_gate_cells(hhds::Graph* g, std::string_view from_pass, const std::function<bool(const hhds::Graph*)>& is_boxed) {
  if (g == nullptr) {
    return 0;
  }
  int done = 0;
  for (int round = 0; round < 16; ++round) {
    const int cells = inline_clock_gate_round(g, from_pass, is_boxed);
    if (cells == 0) {
      break;
    }
    done += cells;
  }
  return done;
}

namespace {
// A GATE CHAIN is walked one cell at a time, each contributing its own enable.
// The bound is a runaway guard, not a design limit: a clock cone is
// structurally allowed to be cyclic (nothing type-checks it), and minion's
// deepest real chain — `cgate_txfma` -> `txfma_top` -> a per-stage re-gate — is
// three cells.
constexpr int kMaxGateChain = 16;

[[nodiscard]] std::optional<Icg_cone> clock_op_depth(const hhds::Pin_class& clock_pin, const Design_clocks& clocks, int depth);
[[nodiscard]] std::optional<Icg_cone> resolve_icg_depth(const hhds::Pin_class& clock_pin, const Design_clocks& clocks, int depth);

// Absorb an inner cell's cone into `outer_cone`: the chain's clock is the INNER
// cell's clock (recursively, the chain's root) and the guards ACCUMULATE — a
// flop behind `gate(gate(clk, e0), e1)` commits only when e0 AND e1 are true.
// `outer_inverted` is the inversion picked up between the two cells.
void absorb_chain(Icg_cone& outer_cone, const Icg_cone& inner, bool outer_inverted) {
  outer_cone.clock = inner.clock;
  outer_cone.clock_inverted = inner.clock_inverted != outer_inverted;
  outer_cone.div = inner.div;  // v1 refuses div != 1 at every lowering
  const auto required = inner.required_enables();
  const auto optional = inner.optional_enables();
  outer_cone.enables.insert(outer_cone.enables.end() - outer_cone.optional_count, required.begin(), required.end());
  outer_cone.enables.insert(outer_cone.enables.end(), optional.begin(), optional.end());
  outer_cone.optional_count += optional.size();
}
}  // namespace

std::optional<Icg_cone> resolve_icg(const hhds::Pin_class& clock_pin, const Design_clocks& clocks) { return resolve_icg_depth(clock_pin, clocks, 0); }

namespace {
std::optional<Icg_cone> resolve_icg_depth(const hhds::Pin_class& clock_pin, const Design_clocks& clocks, int depth) {
  if (clock_pin.is_invalid() || clock_pin.is_const() || gu::is_graph_input_pin(clock_pin)) {
    return std::nullopt;
  }
  // Descend the boolean-SHAPING wrappers first. A flop's clock_pin is usually
  // the `And` itself, but a LATCH's enable arrives wrapped: tolg lowers
  // `if !clk and en { … }` to `enable = Mux(cone, 0, 1)`, so requiring the
  // driver to BE an And silently missed every Pyrope/slang gated latch. Any
  // inversion picked up on the way folds into the gate's edge below.
  const Phase outer = resolve_phase(clock_pin);
  if (outer.net.is_invalid() || outer.net.is_const() || gu::is_graph_input_pin(outer.net)) {
    return std::nullopt;
  }
  auto n = outer.net.get_master_node();
  if (gu::type_op_of(n) != Ntype_op::And) {
    return std::nullopt;
  }
  Icg_cone icg;
  int n_clock = 0;
  for (auto sink : n.inp_sorted_pins()) {  // read-only walk
    auto drv = sink.get_driver_pin();
    if (drv.is_invalid()) {
      return std::nullopt;
    }
    // A CONSTANT operand is a WIDTH MASK, not an enable. `x & 1` is how the
    // slang reader spells a 1-bit boolean control, so `posedge ~clk` arrives as
    // `And(Not(Get_mask(clk)), 1)`. Reading that constant as an enable made an
    // INVERTED CLOCK look like a gated one, which silently threw the inversion
    // away and un-fixed the negedge-vs-posedge case.
    if (drv.is_const()) {
      continue;
    }
    // A Clock_cell OPERAND is a gated clock: a gate of a gate, whose cell
    // enable must join this cone's. The default phase walk below goes THROUGH a
    // Clock_cell to its root, so it would see the bare clock (a graph input,
    // which ends the chain) and drop the cell's enable -- a flop on
    // `Clock_cell(clk, a) & b` came out gated by `b` alone. Stop at the cell
    // and absorb it, as the non-clock branch further down does for an inline
    // inner gate.
    if (const auto at_cell = resolve_phase(drv, /*stop_at_clock_cell=*/true); depth < kMaxGateChain && !at_cell.net.is_invalid() && !at_cell.net.is_const()
                                                                              && !gu::is_graph_input_pin(at_cell.net)
                                                                              && gu::type_op_of(at_cell.net.get_master_node()) == Ntype_op::Clock_cell) {
      if (auto inner = clock_op_depth(drv, clocks, depth + 1)) {
        ++n_clock;
        absorb_chain(icg, *inner, outer.inverted);
        continue;
      }
    }
    const auto ph = resolve_phase(drv);
    if (!ph.net.is_invalid() && clocks.is_clock(ph.net)) {
      ++n_clock;
      icg.clock = ph.net;
      // `~clk & en` gates the FALLING edge; an inversion on the way down to the
      // And (a latch's `Mux(cone,0,1)` shaping, or an explicit `!`) flips it too.
      icg.clock_inverted = ph.inverted != outer.inverted;
      // A GATE WHOSE CLOCK IS ITSELF A GATED CLOCK THAT `is_clock` ACCEPTS.
      // The branch below handles an inner gate output that is NOT a clock root;
      // this is the other half. When flops clock directly on the inner gate's
      // output, Design_clocks roots it there, so it arrives HERE and the walk
      // used to stop at it: CORE-ET's CSR file holds prim_write_commit_en latch
      // pairs on `clock_wb & en_1p` with `clock_wb = clk_i & en_q` (a
      // prim_clk_gate output that the CSR flops clock on), and B08
      // (intpipe_top) was refused as "3 clock nets" -- clk_i, clock_wb and
      // prim_mul_div's gated `clock` -- for one real clock. A gate of a gate is
      // one gate: the inner cell's clock and inversion compose, and its enables
      // join this cone's. Ported from the d2 branch (90583be13), where it
      // resolved the same four CORE-ET tops. A graph input is a true root and
      // ends the chain; the depth bound is the runaway guard shared with the
      // non-clock branch.
      if (!gu::is_graph_input_pin(ph.net) && depth < kMaxGateChain) {
        if (auto inner = resolve_icg_depth(ph.net, clocks, depth + 1)) {
          absorb_chain(icg, *inner, icg.clock_inverted);
        }
      }
      continue;
    }
    // A GATE ON AN ALREADY GATED CLOCK. `is_clock` cannot see this operand as a
    // clock — only nets a flop actually clocks on (plus a conventionally named
    // input) are roots, and an intermediate gate output is neither — so without
    // recursing here the inner gate is filed as an ENABLE, the cone comes out
    // with ZERO clock operands, and the whole chain is refused as "some other
    // derived clock". minion's VPU lane cascades three of these
    // (`cgate_txfma` -> `txfma_top` -> a per-stage re-gate), which is why the
    // recursion lives HERE, in the shared recognizer, rather than in any one
    // consumer's private matcher.
    if (depth < kMaxGateChain) {
      if (auto inner = clock_op_depth(drv, clocks, depth + 1)) {
        ++n_clock;
        absorb_chain(icg, *inner, outer.inverted);
        continue;
      }
    }
    // The other operand may already have contributed an optional suffix.
    // A structural AND operand is required regardless of traversal order.
    icg.enables.insert(icg.enables.end() - icg.optional_count, drv);
  }
  // EXACTLY ONE clock operand, and at least one non-constant enable. Zero clock
  // operands means we could not tell which is the clock; more than one means the
  // cone is an AND of clocks, which is not a gate. Both are ambiguous, and
  // guessing here is how the enable gets classified as the clock -- fail closed
  // instead. No enables at all means this was a mask, not a gate: leave it to
  // resolve_phase, which already treats `x & 1` as an identity.
  if (n_clock != 1 || icg.enables.empty()) {
    return std::nullopt;
  }
  return icg;
}
}  // namespace

// ---------------------------------------------------------------------------
// Clock_cell: recognition and materialization.

hhds::Pin_class clock_cell_enable(hhds::Graph& graph, const hhds::Node_class& cell, Optional_gate_mode mode) {
  const auto required = gu::get_driver_of_sink_name(cell, "en");
  if (mode == Optional_gate_mode::Bypass) {
    return required;
  }
  const auto optional = gu::get_driver_of_sink_name(cell, "clock_gate_optional_enable");
  if (optional.is_invalid() || const_is(optional, 1) || required == optional || (!required.is_invalid() && const_is(required, 0))) {
    return required;
  }
  if (required.is_invalid() || const_is(required, 1) || const_is(optional, 0)) {
    return optional;
  }
  auto conjunction = gu::create_typed_node(graph, Ntype_op::And, 1);
  required.connect_sink(gu::setup_sink_pid(conjunction, 0));
  optional.connect_sink(gu::setup_sink_pid(conjunction, 0));
  auto result = conjunction.create_driver_pin(0);
  gu::set_ubits(result, 1);
  return result;
}

std::optional<Icg_cone> clock_cell_cone(const hhds::Node_class& n, const Design_clocks& clocks) {
  if (gu::type_op_of(n) != Ntype_op::Clock_cell) {
    return std::nullopt;
  }
  Icg_cone c;
  const auto ref = gu::get_driver_of_sink_name(n, "clk_ref");
  if (ref.is_invalid()) {
    return std::nullopt;
  }
  // Fold any inversion picked up on the way to the reference into the cone's
  // edge, exactly as the inline path does -- so a Clock_cell fed `~clk` and one
  // carrying invert=true are the SAME operation and canonicalize together.
  const Phase ph = resolve_phase(ref);
  c.clock = ph.net.is_invalid() ? ref : ph.net;
  // `invert` (the active-low gate flavour) does NOT change the reference edge a
  // consumer commits on -- see the note in resolve_phase. It only moves the
  // enable's sample point, which this cone type does not carry.
  c.clock_inverted = ph.inverted;
  if (const auto d = gu::get_driver_of_sink_name(n, "div"); d.is_const()) {
    const auto& dv = gu::const_of(d);
    c.div = (dv.is_just_i64() && dv.to_just_i64() > 0) ? static_cast<int>(dv.to_just_i64()) : 0;
  }
  if (const auto en = gu::get_driver_of_sink_name(n, "en"); !en.is_invalid() && !const_is(en, 1)) {
    c.enables.push_back(en);
  }
  if (const auto optional = gu::get_driver_of_sink_name(n, "clock_gate_optional_enable"); !optional.is_invalid()) {
    c.enables.push_back(optional);
    c.optional_count = 1;
  }
  (void)clocks;  // clock identity is structural here: clk_ref IS the reference by construction
  return c;
}

std::optional<Icg_cone> clock_op_of(const hhds::Pin_class& clock_pin, const Design_clocks& clocks) { return clock_op_depth(clock_pin, clocks, 0); }

namespace {

// Peel the WIDTH MASK the Pyrope round trip puts on a one-bit output: it spells
// the width as `(value & 1)`. That outer And is a mask, not the clock gate
// itself; left in place it has one real operand and every strict two-arm gate
// test below rejects the cell (Minion's prim_clk_gate included). Peel only a
// known-one mask with exactly one non-constant operand -- the real gate has two
// and therefore remains the anchor. Shared by `match_icg_def` (the def-body
// matcher) and `state_free_gate_cone` (the latch-less wrapper), which must not
// disagree about what the anchor is.
hhds::Pin_class peel_width_mask(hhds::Pin_class inner) {
  for (int hops = 0; hops < 4 && !inner.is_invalid() && !inner.is_const() && !gu::is_graph_input_pin(inner); ++hops) {
    auto node = inner.get_master_node();
    if (gu::type_op_of(node) != Ntype_op::And) {
      break;
    }
    hhds::Pin_class value;
    int values = 0;
    bool mask = true;
    for (auto sink : node.inp_sorted_pins()) {  // read-only walk
      auto drv = sink.get_driver_pin();
      if (drv.is_const()) {
        mask = mask && const_is(drv, 1);
      } else if (!drv.is_invalid()) {
        value = drv;
        ++values;
      }
    }
    if (!mask || values != 1) {
      break;
    }
    inner = value;
  }
  return inner;
}

// A def INPUT pin -> the parent pin driving that instance sink. Invalid when
// `def_in` is not a graph input of the def, or when the parent left that port
// dangling: only a port the PARENT already drives can be re-rooted read-only.
hhds::Pin_class parent_driver_of(const hhds::Node_class& inst, const std::shared_ptr<hhds::GraphIO>& gio, const hhds::Pin_class& def_in) {
  if (def_in.is_invalid() || !gio || !gu::is_graph_input_pin(def_in)) {
    return {};
  }
  const auto nm = gu::pin_name_of(def_in);
  for (const auto& d : gio->get_input_pin_decls()) {
    if (d.name != nm) {
      continue;
    }
    for (auto sink : inst.inp_sorted_pins()) {  // read-only walk
      if (static_cast<uint32_t>(sink.get_port_id()) == static_cast<uint32_t>(d.port_id)) {
        return sink.get_driver_pin();
      }
    }
    break;
  }
  return {};
}

// An INSTANTIATED gate cell, re-rooted onto the parent READ-ONLY.
//
// The flop's `clock_pin` is a `Sub` output, so the local cone walk necessarily
// stops at the boundary. `root_port` above already decodes the def structurally
// to find the clock ROOT; this adds the ENABLE it deliberately discards, which
// is the whole reason a consumer used to have to INLINE the cell first.
//
// Doing it here rather than in each consumer is the point: `clock_op_of` is the
// ONE recognizer, so lec, the phase schedule and inou.cgen.sim all gain the
// hierarchical answer from this single place -- and pass.synth, which never
// asks, keeps its gate cells intact and as high in the hierarchy as they were
// written (a materializing PASS would have to be explicitly kept out of the
// synth recipe; a query is inert by construction).
//
// LIMIT, refused BY NAME rather than approximated: the def's enable must reduce
// to one of the def's own INPUT PORTS, because only then does it name a pin the
// PARENT already drives. `materialize_clock_cells` handles a deeper in-def cone
// by CLONING it into the caller (Cone_cloner) -- manufacturing the parent pin
// that does not otherwise exist. A reader cannot do that, and must not.
std::optional<Icg_cone> clock_op_depth(const hhds::Pin_class& clock_pin, const Design_clocks& clocks, int depth);

// The STATE-FREE gate flavour: a plain `assign clk_o = clk_i & en;` wrapper is a
// clock gate too, and refusing it leaves the flop it clocks with an unfoldable
// "derived clock" for want of a latch nobody wrote. `inline_clock_gate_cells`
// recognized this arm by INLINING any state-free callee and letting the local
// matcher see the resulting And; read-only, the shape has to be matched in the
// def and re-rooted instead.
//
// `match_icg_def` cannot do this on its own: with no latch there is no
// transparency window to say WHICH operand is the clock, and a def body holds no
// flop to ask. Here in the PARENT that question is answerable --
// `Design_clocks::is_clock` is the same discriminator `resolve_icg` uses locally
// (and the very confusion its keying guards against: picking the ENABLE of a
// `clk & en` as the clock operand).
std::optional<Icg_cone> state_free_gate_cone(const hhds::Pin_class& clock_pin, const hhds::Node_class& inst, hhds::Graph* def,
                                             const std::shared_ptr<hhds::GraphIO>& gio, const Design_clocks& clocks, int depth);

std::optional<Icg_cone> sub_icg_cone(const hhds::Pin_class& clock_pin, const Design_clocks& clocks, int depth) {
  if (clock_pin.is_invalid() || clock_pin.is_const() || gu::is_graph_input_pin(clock_pin)) {
    return std::nullopt;
  }
  auto inst = clock_pin.get_master_node();
  if (inst.is_invalid() || gu::type_op_of(inst) != Ntype_op::Sub) {
    return std::nullopt;
  }
  auto def = inst.get_subnode_graph();
  auto gio = inst.get_subnode_io();
  if (!def || !gio) {
    return std::nullopt;  // body-less blackbox: nothing to recognize
  }
  auto gate = match_icg_def(def.get());
  if (!gate) {
    return state_free_gate_cone(clock_pin, inst, def.get(), gio, clocks, depth);
  }

  // The def output this pin actually reads must be the gate's clock output; an
  // ICG with a second output read elsewhere is not gating THIS pin.
  {
    bool is_gate_out = false;
    for (const auto& d : gio->get_output_pin_decls()) {
      if (d.name == gu::pin_name_of(gate->out)) {
        is_gate_out = static_cast<uint32_t>(clock_pin.get_port_id()) == static_cast<uint32_t>(d.port_id);
        break;
      }
    }
    if (!is_gate_out) {
      return std::nullopt;
    }
  }

  auto clk_src = parent_driver_of(inst, gio, gate->clk_in);
  auto en_src = parent_driver_of(inst, gio, gate->enable_cone);
  if (clk_src.is_invalid() || en_src.is_invalid()) {
    return std::nullopt;  // in-def enable cone: the caller refuses by name
  }

  Icg_cone cone;
  cone.div = 1;
  cone.enables.push_back(en_src);

  // The parent clock may itself be gated: one guard per cell down to the root,
  // exactly as the materialized-cell branch below does. That path resolves
  // clk_src's own phase internally, so it must NOT be pre-folded here.
  if (depth < kMaxGateChain) {
    if (auto inner = clock_op_depth(clk_src, clocks, depth + 1)) {
      Icg_cone chained = cone;
      absorb_chain(chained, *inner, /*inverted=*/false);
      return chained;
    }
  }
  // `Icg_cone::clock` is contracted to be the clock operand RESOLVED TO ITS
  // ROOT, with any inversion picked up on the way recorded in `clock_inverted`
  // -- exactly what `resolve_icg_depth` and `clock_cell_cone` do for the two
  // other entry points. Handing back the raw instance driver instead would ship
  // a `~clk`-fed gate cell as an un-inverted cone: `Cgen_sim::icg_guards` gates
  // rise-vs-fall commit on `clock_inverted` alone, so the guards would fold into
  // the RISE pass and every flop behind that cell would commit half a period
  // early -- the same silent negedge-vs-posedge loss resolve_icg_depth calls out.
  const Phase cph = resolve_phase(clk_src);
  cone.clock = cph.net.is_invalid() ? clk_src : cph.net;
  cone.clock_inverted = cph.inverted;
  return cone;
}

std::optional<Icg_cone> state_free_gate_cone(const hhds::Pin_class& clock_pin, const hhds::Node_class& inst, hhds::Graph* def,
                                             const std::shared_ptr<hhds::GraphIO>& gio, const Design_clocks& clocks, int depth) {
  if (def == nullptr || !gio) {
    return std::nullopt;
  }
  // Entirely state-free, and no nested Sub (opaque here, so treat it as state) --
  // the same test the inliner applied before it absorbed such a callee.
  for (auto dn : def->body().nodes()) {
    const auto dop = gu::type_op_of(dn);
    if (dop == Ntype_op::Latch || dop == Ntype_op::Flop || dop == Ntype_op::Fflop || dop == Ntype_op::Memory || dop == Ntype_op::Sub) {
      return std::nullopt;
    }
  }
  // The def output this pin reads.
  std::string oname;
  for (const auto& d : gio->get_output_pin_decls()) {
    if (static_cast<uint32_t>(d.port_id) == static_cast<uint32_t>(clock_pin.get_port_id())) {
      oname = d.name;
      break;
    }
  }
  if (oname.empty()) {
    return std::nullopt;
  }
  auto opin = def->get_output_pin(oname);
  if (opin.is_invalid()) {
    return std::nullopt;
  }
  hhds::Pin_class inner = opin.get_driver_pin();  // output pin is a sink: one driver
  inner = peel_width_mask(inner);
  if (inner.is_invalid() || inner.is_const() || gu::is_graph_input_pin(inner)) {
    return std::nullopt;
  }
  auto gate_node = inner.get_master_node();
  if (gu::type_op_of(gate_node) != Ntype_op::And) {
    return std::nullopt;
  }
  // Exactly two non-constant operands, and BOTH must be def input ports: only
  // then does each name a pin the parent already drives. Every CONSTANT operand
  // must be an all-ones width mask -- `clk & en & 0` is a tied-off cell whose
  // output never moves, and reporting it as a live gate on `clk` would hand a
  // consumer a commit class the netlist does not have.
  std::vector<hhds::Pin_class> operands;
  for (auto sink : gate_node.inp_sorted_pins()) {  // read-only walk
    auto drv = sink.get_driver_pin();
    if (drv.is_const()) {
      if (!const_is(drv, 1) && !const_is(drv, -1)) {
        return std::nullopt;
      }
      continue;
    }
    if (drv.is_invalid() || !gu::is_graph_input_pin(drv)) {
      return std::nullopt;
    }
    operands.push_back(drv);
  }
  if (operands.size() != 2) {
    return std::nullopt;
  }
  auto p0 = parent_driver_of(inst, gio, operands[0]);
  auto p1 = parent_driver_of(inst, gio, operands[1]);
  if (p0.is_invalid() || p1.is_invalid()) {
    return std::nullopt;
  }
  // Which side is the clock? Ask the design, never the port name.
  const bool c0 = clocks.is_clock(p0);
  const bool c1 = clocks.is_clock(p1);
  if (c0 == c1) {
    return std::nullopt;  // neither or both: not a gate we can name
  }
  Icg_cone cone;
  cone.clock = c0 ? p0 : p1;
  cone.div = 1;
  cone.enables.push_back(c0 ? p1 : p0);
  if (depth < kMaxGateChain) {
    if (auto chained_inner = clock_op_depth(cone.clock, clocks, depth + 1)) {
      Icg_cone chained = cone;
      absorb_chain(chained, *chained_inner, /*inverted=*/false);
      return chained;
    }
  }
  return cone;
}

std::optional<Icg_cone> clock_op_depth(const hhds::Pin_class& clock_pin, const Design_clocks& clocks, int depth) {
  if (clock_pin.is_invalid()) {
    return std::nullopt;
  }
  // A materialized cell wins: once the gate is a Clock_cell the And cone that
  // produced it is gone, and reading the cell is exact rather than a re-match.
  // `stop_at_clock_cell` is what keeps a CHAIN visible: the default walk
  // canonicalizes straight through a cell to its reference clock, which is the
  // right answer for a commit CLASS but silently discards the inner cell's
  // enable — and an enable dropped from a guard is a commit that should not
  // have happened.
  const Phase outer = resolve_phase(clock_pin, /*stop_at_clock_cell=*/true);
  if (!outer.net.is_invalid() && !gu::is_graph_input_pin(outer.net) && !outer.net.is_const()) {
    if (auto c = clock_cell_cone(outer.net.get_master_node(), clocks)) {
      c->clock_inverted = c->clock_inverted != outer.inverted;
      // A cell whose clk_ref is ITSELF a clock operation: absorb it, so a
      // chain contributes one guard per cell.
      if (depth < kMaxGateChain) {
        if (const auto ref = gu::get_driver_of_sink_name(outer.net.get_master_node(), "clk_ref"); !ref.is_invalid()) {
          if (auto inner = clock_op_depth(ref, clocks, depth + 1)) {
            Icg_cone chained = *c;  // keeps this cell's own enable
            absorb_chain(chained, *inner, outer.inverted);
            return chained;
          }
        }
      }
      return c;
    }
  }
  // An INSTANTIATED gate: recognized read-only and re-rooted onto the parent,
  // so no consumer has to inline the cell to see its enable.
  if (auto sub = sub_icg_cone(clock_pin, clocks, depth)) {
    return sub;
  }
  return resolve_icg_depth(clock_pin, clocks, depth);
}
}  // namespace

namespace {

// One gate output's shape test: match_icg_def's per-output body, shared with
// materialize_inline_clock_gates (the same gate spelled in a module body rather
// than in a cell def). `inner` is the driver of the candidate clock output;
// `abort` reports a shape that rules the WHOLE def out (an inverted clock
// port, a polarity-flipped latch operand, an operand that is neither). The
// result leaves `out` unset.
std::optional<Icg_def_match> match_icg_driver(hhds::Pin_class inner, bool& abort, bool allow_parent_cell = false) {
  inner = peel_width_mask(inner);  // see the helper: `(value & 1)` is a width mask, not the gate
  if (inner.is_invalid() || inner.is_const() || gu::is_graph_input_pin(inner)) {
    return std::nullopt;
  }
  // The CANONICAL cell: a Pyrope `Clock(clock_pin=clk, enable=en)` body is
  // one Clock_cell on a clock input port, the enable already its `en`.
  if (const auto cell = inner.get_master_node(); gu::type_op_of(cell) == Ntype_op::Clock_cell) {
    if (!gu::get_driver_of_sink_name(cell, "clock_gate_optional_enable").is_invalid()) {
      return std::nullopt;  // the single-enable wrapper match cannot represent both roles
    }
    const auto ref = gu::get_driver_of_sink_name(cell, "clk_ref");
    const auto en = gu::get_driver_of_sink_name(cell, "en");
    const auto div = gu::get_driver_of_sink_name(cell, "div");
    const auto inv = gu::get_driver_of_sink_name(cell, "invert");
    if (!ref.is_invalid() && gu::is_graph_input_pin(ref) && !en.is_invalid() && (div.is_invalid() || const_is(div, 1))
        && (inv.is_invalid() || inv.is_const())) {
      Icg_def_match m;
      m.clk_in = ref;
      m.enable_cone = en;
      m.invert = !inv.is_invalid() && inv.is_known_true();
      return m;
    }
    return std::nullopt;
  }
  const Phase op_ph = resolve_phase(inner, /*stop_at_clock_cell=*/true);
  if (op_ph.net.is_invalid() || gu::is_graph_input_pin(op_ph.net) || op_ph.net.is_const()) {
    return std::nullopt;
  }
  auto gate = op_ph.net.get_master_node();
  const auto raw_gate_op = gu::type_op_of(gate);
  if (raw_gate_op != Ntype_op::And && raw_gate_op != Ntype_op::Or) {
    return std::nullopt;
  }
  // Technology mapping may spell clk & L as NOR(~clk, ~L). Normalize
  // De Morgan polarity before classifying the two operands. An inversion
  // of the actual clock still fails the operand-polarity check below.
  const auto gate_op = op_ph.inverted ? (raw_gate_op == Ntype_op::And ? Ntype_op::Or : Ntype_op::And) : raw_gate_op;
  // Split the And's operands into "the one holding a latch below it" (the
  // enable) and "the bare input port" (the clock). This is the STRUCTURAL
  // anchor that replaces the name heuristic: a gate cell's own body holds no
  // flop, so Design_clocks has no root to offer inside the def.
  hhds::Pin_class clk_port, latched;
  int n_ports = 0, n_latched = 0;
  for (auto sink : gate.inp_sorted_pins()) {  // read-only walk
    auto drv = sink.get_driver_pin();
    if (drv.is_invalid() || drv.is_const()) {
      continue;  // a width mask, not an operand
    }
    // The immediate parent supplies BOTH the clock operand and the latch
    // window. Walking through it to the root here would silently discard
    // its enable when the inline gate becomes a Clock_cell. A definition
    // match still has to bind to an actual input port.
    const Phase ph = resolve_phase(drv, /*stop_at_clock_cell=*/true);
    // The operand POLARITIES are part of the shape, and the match result
    // carries neither: `clk & L` / `clk | ~L` gate the reference edges with
    // enable L, while `clk & ~L` (enable ~L) or `~clk & L` (the falling edge)
    // are different gates. Accepting them dropped the inversion, so a design
    // whose gate enable was inverted came back PROVEN against the original.
    if (!ph.net.is_invalid()
        && (gu::is_graph_input_pin(ph.net) || (allow_parent_cell && !ph.net.is_const() && gu::type_op_of(ph.net.get_master_node()) == Ntype_op::Clock_cell))) {
      if (ph.inverted != op_ph.inverted) {
        abort = true;
        return std::nullopt;
      }
      ++n_ports;
      clk_port = ph.net;
      continue;
    }
    if (!ph.net.is_invalid() && !ph.net.is_const() && gu::type_op_of(ph.net.get_master_node()) == Ntype_op::Latch) {
      if (ph.inverted != ((gate_op == Ntype_op::Or) != op_ph.inverted)) {
        abort = true;
        return std::nullopt;
      }
      ++n_latched;
      latched = ph.net;
      continue;
    }
    abort = true;
    return std::nullopt;  // an operand that is neither: not a gate cell
  }
  if (n_ports != 1 || n_latched != 1) {
    return std::nullopt;
  }
  // CONFIRM the latch is the enable sampler for THIS clock: it must be
  // transparent on the opposite phase of the same port. Conditional-call
  // lowering may additionally qualify that enable with __valid, spelling the
  // cone as `(!clk) & __valid`; search an And-only qualifier cone instead of
  // requiring the whole expression to reduce to clk. Without the clock-phase
  // leaf check a module that ANDs a clock with an unrelated latched data bit
  // would match and sample its "enable" at an arbitrary time.
  auto latch_node = latched.get_master_node();
  const auto latch_enable = gu::get_driver_of_sink_name(latch_node, "enable");
  // EVERY leaf of that And cone is checked, not just "one of them is the
  // clock phase": the match result carries only `latch_transparent_arm`, so a
  // qualifier operand is DROPPED, and the Clock_cell built from it re-samples
  // its enable on every reference edge instead of holding while the qualifier
  // is low. A vendor/DFT gate spelled `(!clk) & test_en` would therefore tick
  // its gated clock on cycles the RTL holds, advancing downstream registers a
  // cycle early -- wrong state, silently. Only the activation spelling this
  // relaxation exists for (`(!clk) & __valid`, whose guard the caller-side
  // Clock_cell already carries) is accepted; anything else falls back to the
  // ordinary latch model, which is exact.
  const auto is_activation_qualifier = [&](const hhds::Pin_class& pin) {
    const auto root = control_root(pin).net;
    return !root.is_invalid() && gu::is_graph_input_pin(root) && gu::pin_name_of(root) == "__valid";
  };
  std::function<bool(hhds::Pin_class, int, bool&)> scan_enable;
  scan_enable = [&](hhds::Pin_class pin, int depth, bool& saw_clock) {
    if (pin.is_invalid() || depth > 16) {
      return false;
    }
    const auto phase = resolve_phase(pin, /*stop_at_clock_cell=*/true);
    if (!phase.net.is_invalid() && phase.net.get_class_index() == clk_port.get_class_index() && phase.inverted == (gate_op == Ntype_op::And)) {
      saw_clock = true;
      return true;
    }
    if (pin.is_const()) {
      return const_is(pin, 1) || const_is(pin, -1);  // an always-true And operand changes nothing
    }
    if (!gu::is_graph_input_pin(pin) && gu::type_op_of(pin.get_master_node()) == Ntype_op::And) {
      for (auto sink : pin.get_master_node().inp_sorted_pins()) {  // read-only walk
        if (!scan_enable(sink.get_driver_pin(), depth + 1, saw_clock)) {
          return false;
        }
      }
      return true;
    }
    return is_activation_qualifier(pin);
  };
  bool saw_clock_phase = false;
  if (!scan_enable(latch_enable, 0, saw_clock_phase) || !saw_clock_phase) {
    return std::nullopt;
  }
  // A latch reset (`if (force) en_l = 1; else if (!clk) en_l = en;`) changes
  // the latched enable while the clock is HIGH -- an extra edge on the gated
  // clock that a Clock_cell, which samples its enable at the reference edge
  // only, cannot express. Such a latch keeps its ordinary (exact) model.
  if (const auto reset = gu::get_driver_of_sink_name(latch_node, "reset_pin"); !reset.is_invalid() && !(reset.is_const() && reset.is_known_false())) {
    abort = true;
    return std::nullopt;
  }
  auto arm = latch_transparent_arm(latch_node);
  if (arm.is_invalid()) {
    arm = gu::get_driver_of_sink_name(latch_node, "din");  // raw yosys D/EN shape
  }
  if (arm.is_invalid()) {
    return std::nullopt;
  }
  Icg_def_match m;
  m.clk_in = clk_port;
  m.enable_cone = arm;
  m.invert = gate_op == Ntype_op::Or;
  return m;
}

}  // namespace

std::optional<Icg_def_match> match_icg_def(hhds::Graph* def) {
  if (def == nullptr) {
    return std::nullopt;
  }
  auto gio = def->get_io();
  if (!gio) {
    return std::nullopt;
  }
  // A gate cell has exactly one clock output. Try each declared output; the
  // shape test is strict enough that at most one can match.
  for (const auto& od : gio->get_output_pin_decls()) {
    auto opin = def->get_output_pin(od.name);
    if (opin.is_invalid()) {
      continue;
    }
    bool abort = false;
    auto m = match_icg_driver(opin.get_driver_pin(), abort);  // output pin is a sink: one driver
    if (abort) {
      return std::nullopt;
    }
    if (m) {
      m->out = opin;
      return m;
    }
  }
  return std::nullopt;
}

namespace {

// Clone the COMBINATIONAL cone rooted at `d` (a pin inside `def`) into
// `parent`, re-rooting the def's graph inputs onto the instance's drivers.
//
// Fails closed (invalid pin) on anything that is not pure comb -- a state
// element, a Memory, a nested Sub. That is the boundary that keeps this from
// becoming an inline: only a function of nets the parent ALREADY drives may
// cross, so no state and no new compare point comes with it.
class Cone_cloner {
public:
  Cone_cloner(hhds::Graph* parent, hhds::Graph* def, const hhds::Node_class& inst, const absl::flat_hash_map<std::string, uint32_t>& in_name2pid)
      : parent_(parent), def_(def), inst_(inst), in_name2pid_(in_name2pid) {}

  [[nodiscard]] bool failed() const { return failed_; }

  hhds::Pin_class clone(const hhds::Pin_class& d, int depth = 0) {
    if (d.is_invalid() || depth > 64) {
      failed_ = true;
      return {};
    }
    if (d.is_const()) {
      return gu::create_const(*parent_, gu::const_of(d));
    }
    if (auto it = cache_.find(d); it != cache_.end()) {
      return it->second;
    }
    if (gu::is_graph_input_pin(d)) {
      auto pit = in_name2pid_.find(std::string{gu::pin_name_of(d)});
      if (pit == in_name2pid_.end()) {
        failed_ = true;
        return {};
      }
      auto res = driver_feeding(pit->second);
      if (res.is_invalid()) {
        failed_ = true;  // the parent left the port dangling: refuse rather than invent a value
        return {};
      }
      cache_[d] = res;
      return res;
    }
    auto n = d.get_master_node();
    const auto op = gu::type_op_of(n);
    // IO is listed explicitly: it is loop_FIRST, not loop_last, so the band test
    // alone would clone a boundary node into the parent graph. Every reachable
    // IO driver pin is caught by the is_graph_input_pin arm above; this keeps
    // the refusal total for any that is not.
    if (Ntype::is_loop_last(op) || op == Ntype_op::IO) {
      failed_ = true;  // state or hierarchy in the enable cone: not a plain function of the ports
      return {};
    }
    auto neo = gu::create_typed_node(*parent_, op);
    // Carry the source span only -- NOT the name. A cloned cone node is a new
    // node in the parent's namespace, and copying the def-local name would
    // collide across two instances of the same cell.
    if (auto a = n.attr(hhds::attrs::srcid); a.has() && a.get() != 0 && def_ != nullptr) {
      neo.attr(hhds::attrs::srcid).set(parent_->source_locator().import_from(def_->source_locator(), a.get()));
    }
    auto res = neo.create_driver_pin(d.get_port_id());
    cache_[d] = res;  // before recursing: a diamond re-uses the clone, a cycle would recurse forever
    // SNAPSHOT: clone() recurses and creates nodes/pins/edges in the PARENT,
    // and driver_feeding() can clone a constant into it too, so a live pin view
    // would be invalidated mid-walk. inp_pins_snapshot() is the SORTED walk
    // (node-as-pin port 0 first, then ascending port order) copied into a small
    // vector -- the raw inp_pins() would drop port 0, a real operand slot.
    // Singular get_driver_pin() is sound here: the one sink livehd lets carry
    // two drivers is a compact loop's carry-in, and that node is a Sub, which
    // the is_loop_last refusal above has already rejected.
    for (auto sink : n.inp_pins_snapshot()) {
      auto sp = neo.create_sink_pin(sink.get_port_id());
      auto dp = clone(sink.get_driver_pin(), depth + 1);
      if (dp.is_invalid()) {
        failed_ = true;
        return {};
      }
      dp.connect_sink(sp);
    }
    gu::set_bits(res, std::max(1, static_cast<int>(gu::bits_of(d))));
    return res;
  }

private:
  hhds::Pin_class driver_feeding(uint32_t pid) {
    // Read-only pin walk; the const clone is deliberately OUTSIDE it, because
    // it creates a node in the parent graph -- the graph being walked.
    hhds::Pin_class drv;
    for (auto sink : inst_.inp_sorted_pins()) {
      if (static_cast<uint32_t>(sink.get_port_id()) != pid) {
        continue;
      }
      drv = sink.get_driver_pin();
      break;
    }
    if (drv.is_invalid()) {
      return {};
    }
    if (drv.is_const()) {
      return gu::create_const(*parent_, gu::const_of(drv));
    }
    return drv;
  }

  hhds::Graph* parent_;
  hhds::Graph* def_;
  hhds::Node_class inst_;
  const absl::flat_hash_map<std::string, uint32_t>& in_name2pid_;
  absl::flat_hash_map<hhds::Pin_class, hhds::Pin_class> cache_;
  bool failed_ = false;
};

}  // namespace

namespace {

// Walk a control pin back through the IDENTITY wrappers a typed port read picks
// up, to the graph INPUT it comes from. Invalid when it does not come from one.
hhds::Pin_class walk_to_graph_input(hhds::Pin_class p) {
  for (int hops = 0; hops < 8 && !p.is_invalid(); ++hops) {
    if (gu::is_graph_input_pin(p)) {
      return p;
    }
    if (p.is_const()) {
      return {};
    }
    auto n = p.get_master_node();
    const auto op = gu::type_op_of(n);
    if (op != Ntype_op::Get_mask && op != Ntype_op::Sext && op != Ntype_op::Set_mask) {
      return {};
    }
    p = gu::first_value_driver(n);
  }
  return {};
}

// The names of `def`'s INPUT ports that are used as a CLOCK inside it — either
// directly by a state element's `clock_pin`, or (recursively) by a nested
// instance's own clock port.
//
// This is what makes a gate recognizable when its output does not clock
// anything in the module that BUILDS it. That is not an exotic case: minion
// gates `ctrl_frf_clk` in `txfmafrac_top` and passes it DOWN into `txfma_f0`,
// so a scan that only looks at local `clock_pin`s sees no clock driver at all
// and the gate stays an opaque `Sub`.
absl::flat_hash_set<std::string> clock_port_names(hhds::Graph* def, int depth) {
  absl::flat_hash_set<std::string> out;
  if (def == nullptr || depth > 8) {
    return out;
  }
  // A GATE CELL's own clock port. Its only state element is the enable latch,
  // whose gate is its ENABLE (a latch has no clock_pin), so the scan below
  // finds nothing and the cell looks like it has
  // no clock port at all. That breaks a GATE CHAIN: the outer gate's clk port is
  // fed by the inner gate's output, and without this the inner one is never seen
  // as driving a clock, never materializes, and stays an opaque Sub -- which
  // then makes the outer cell's reference clock a derived net.
  if (auto m = match_icg_def(def); m.has_value() && !m->clk_in.is_invalid()) {
    out.insert(std::string(gu::pin_name_of(m->clk_in)));
  }
  for (auto n : def->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Memory) {
      // EVERY port's clock lane (pid `p*Memory_port_stride + clock_pin`), not
      // just the "clock_pin" name -- that one is port 0's sink only, so a clock
      // reaching port 1+ alone made the port look unclocked.
      gu::for_each_memory_clock_driver(n, [&out](const hhds::Pin_class& d) {
        if (auto in = walk_to_graph_input(d); !in.is_invalid()) {
          out.insert(std::string(gu::pin_name_of(in)));
        }
      });
      continue;
    }
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
      if (auto in = walk_to_graph_input(gu::get_driver_of_sink_name(n, "clock_pin")); !in.is_invalid()) {
        out.insert(std::string(gu::pin_name_of(in)));
      }
      continue;
    }
    if (op != Ntype_op::Sub) {
      continue;
    }
    auto child = n.get_subnode_graph();
    if (!child) {
      continue;
    }
    const auto inner = clock_port_names(child.get(), depth + 1);
    if (inner.empty()) {
      continue;
    }
    auto cio = child->get_io();
    if (!cio) {
      continue;
    }
    absl::flat_hash_set<uint32_t> clk_pids;
    for (const auto& d : cio->get_input_pin_decls()) {
      if (inner.contains(d.name)) {
        clk_pids.insert(static_cast<uint32_t>(d.port_id));
      }
    }
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      if (!clk_pids.contains(static_cast<uint32_t>(sink.get_port_id()))) {
        continue;
      }
      if (auto in = walk_to_graph_input(sink.get_driver_pin()); !in.is_invalid()) {
        out.insert(std::string(gu::pin_name_of(in)));  // a clock threaded straight through
      }
    }
  }
  return out;
}

}  // namespace

int materialize_clock_cells(hhds::Graph* g, std::string_view from_pass, const std::function<bool(const hhds::Graph*)>& is_boxed,
                            const std::function<hhds::Graph*(const hhds::Node_class&)>& resolve_def) {
  if (g == nullptr) {
    return 0;
  }
  // The body to read for an instance: the caller's resolver first (a mapped
  // netlist's cell is a bodyless declaration whose model lives in the `--lib`
  // library), else the instance's own definition (`keep` holds it alive).
  auto def_of = [&resolve_def](const hhds::Node_class& n, std::shared_ptr<hhds::Graph>& keep) -> hhds::Graph* {
    if (resolve_def) {
      if (auto* r = resolve_def(n); r != nullptr) {
        return r;
      }
    }
    keep = n.get_subnode_graph();
    return keep.get();
  };
  // Port ids are the INSTANCE's: its own declaration when it has one (a
  // resolved model may number the same names differently), else the body's.
  auto io_of = [](const hhds::Node_class& n, hhds::Graph* def) {
    auto io = n.get_subnode_io();
    return io ? io : def->get_io();
  };
  // 1. Which nodes drive a state element's clock_pin? Same scan (and the same
  //    node-keyed trap) as inline_clock_gate_cells: the SAME pin reached through
  //    an edge and through out_pins() does not compare equal.
  absl::flat_hash_set<hhds::Class_index> clock_drivers;
  auto note_clock_driver = [&clock_drivers](hhds::Pin_class d) {
    for (int hops = 0; hops < 8 && !d.is_invalid(); ++hops) {
      if (gu::is_graph_input_pin(d) || d.is_const()) {
        break;
      }
      auto dn = d.get_master_node();
      clock_drivers.insert(dn.get_class_index());
      const auto dop = gu::type_op_of(dn);
      if (dop != Ntype_op::Get_mask && dop != Ntype_op::Sext && dop != Ntype_op::Set_mask) {
        break;
      }
      d = gu::first_value_driver(dn);
    }
  };
  for (auto n : g->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Memory) {
      // Every per-port clock lane: the "clock_pin" name is port 0's sink only,
      // so a gate clocking port 1+ (pid 18, 34, ...) was never recognized and
      // stayed an opaque Sub the encoder could only refuse.
      gu::for_each_memory_clock_driver(n, note_clock_driver);
      continue;
    }
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch) {
      note_clock_driver(gu::get_driver_of_sink_name(n, "clock_pin"));
      continue;
    }
    // A gate whose output clocks nothing HERE but is passed DOWN into a child's
    // clock port. Legal per M9's binding rule (a Sub input port is a clock
    // sink), and the common shape in real hierarchy -- without this the gate
    // stays an opaque Sub and every flop below it refuses.
    if (op != Ntype_op::Sub) {
      continue;
    }
    std::shared_ptr<hhds::Graph> keep;
    auto* const def = def_of(n, keep);
    if (def == nullptr) {
      continue;
    }
    const auto cnames = clock_port_names(def, 0);
    if (cnames.empty()) {
      continue;
    }
    auto gio = io_of(n, def);
    if (!gio) {
      continue;
    }
    absl::flat_hash_set<uint32_t> clk_pids;
    for (const auto& d : gio->get_input_pin_decls()) {
      if (cnames.contains(d.name)) {
        clk_pids.insert(static_cast<uint32_t>(d.port_id));
      }
    }
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      if (clk_pids.contains(static_cast<uint32_t>(sink.get_port_id()))) {
        note_clock_driver(sink.get_driver_pin());
      }
    }
  }
  if (clock_drivers.empty()) {
    return 0;
  }
  // 2. Collect the instantiated gate cells (never mutate while walking).
  struct Gate_inst {
    hhds::Node_class inst;
    Icg_def_match m;
    hhds::Graph* def = nullptr;
    std::shared_ptr<hhds::Graph> keep;
  };
  std::vector<Gate_inst> cells;
  for (auto n : g->body().nodes()) {
    if (gu::type_op_of(n) != Ntype_op::Sub || !clock_drivers.contains(n.get_class_index())) {
      continue;
    }
    std::shared_ptr<hhds::Graph> keep;
    auto* const def = def_of(n, keep);
    if (def == nullptr) {
      continue;  // a body-less blackbox needs the DECLARED entry point (not implemented yet)
    }
    if (is_boxed && is_boxed(def)) {
      continue;
    }
    if (auto m = match_icg_def(def)) {
      cells.push_back({n, *m, def, std::move(keep)});
    }
  }
  int done = 0;
  for (const auto& [inst, m, def, keep] : cells) {
    (void)keep;
    auto gio = io_of(inst, def);
    if (!gio) {
      continue;
    }
    absl::flat_hash_map<std::string, uint32_t> in_name2pid;
    for (const auto& d : gio->get_input_pin_decls()) {
      in_name2pid[d.name] = static_cast<uint32_t>(d.port_id);
    }
    uint32_t out_pid = 0;
    bool found = false;
    for (const auto& d : gio->get_output_pin_decls()) {
      if (d.name == gu::pin_name_of(m.out)) {
        out_pid = static_cast<uint32_t>(d.port_id);
        found = true;
        break;
      }
    }
    if (!found) {
      continue;
    }
    // The parent net wired to the def's clock port.
    hhds::Pin_class clk_src;
    if (auto pit = in_name2pid.find(std::string{gu::pin_name_of(m.clk_in)}); pit != in_name2pid.end()) {
      for (auto sink : inst.inp_sorted_pins()) {  // read-only walk
        if (static_cast<uint32_t>(sink.get_port_id()) == pit->second) {
          clk_src = sink.get_driver_pin();
          break;
        }
      }
    }
    if (clk_src.is_invalid()) {
      continue;
    }
    Cone_cloner cc(g, def, inst, in_name2pid);
    auto en_src = cc.clone(m.enable_cone);
    if (cc.failed() || en_src.is_invalid()) {
      continue;  // fail closed: leave the Sub alone and let the consumer refuse by name
    }
    auto cell = gu::create_typed_node(*g, Ntype_op::Clock_cell);
    clk_src.connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
    en_src.connect_sink(gu::setup_sink_by_name(cell, "en"));
    if (m.invert) {
      gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(cell, "invert"));
    }
    auto cq = cell.get_driver_pin(0);
    gu::set_bits(cq, 1);

    // Everything the instance's clock output drove now reads the cell.
    std::vector<hhds::Pin_class> readers;
    // A DRIVER's fanout is a SET, so this stays edge-shaped -- but only for the
    // ONE output pin that matters: out_sorted_pins() finds it by a pin-list
    // step instead of decoding every other output pin's edges and discarding
    // them.
    for (auto drv : inst.out_sorted_pins()) {
      if (static_cast<uint32_t>(drv.get_port_id()) != out_pid) {
        continue;
      }
      for (const auto& e : drv.out_edges()) {
        readers.push_back(e.sink);
      }
    }
    for (const auto& s : readers) {
      cq.connect_sink(s);
    }
    // Drop the instance. This is the step that makes the ICG's LATCH disappear
    // from every latch-counting consumer -- the cell carries the sampling
    // contract instead -- so a design whose only latches were its clock gates
    // stops tripping the hierarchy refusal entirely.
    inst.del_node();
    ++done;
  }
  if (done > 0) {
    livehd::diag::stat(from_pass, "clock-cell-materialized", "progress")
        .msg("{}: materialized {} clock-gate cell(s) as Clock_cell in `{}`", from_pass, done, g->get_name())
        .emit();
  }
  return done;
}

namespace {

// The operand of a one-bit inversion, `EQ(x, 0)` (how a Liberty model spells
// `!x`) or `Not(x)` on a one-bit x; invalid for anything else.
hhds::Pin_class inverted_operand(const hhds::Pin_class& p) {
  if (p.is_invalid() || p.is_const() || gu::is_graph_input_pin(p)) {
    return {};
  }
  const auto n = p.get_master_node();
  const auto op = gu::type_op_of(n);
  if (op != Ntype_op::EQ && op != Ntype_op::Not) {
    return {};
  }
  hhds::Pin_class x;
  int values = 0;
  bool zero = false;
  for (auto sink : n.inp_sorted_pins()) {  // read-only walk
    for (const auto& d : sink.get_driver_pins()) {
      if (op == Ntype_op::EQ && d.is_const() && !zero) {
        const auto& c = gu::const_of(d);
        if (!c.has_unknowns() && c.is_just_i64() && c.to_just_i64() == 0) {
          zero = true;
          continue;
        }
      }
      x = d;
      ++values;
    }
  }
  if (values != 1 || (op == Ntype_op::EQ && !zero) || x.is_const() || gu::bits_of(x) != 1) {
    return {};
  }
  return x;
}

// A mapped clock gate reaches a clock sink spelled in inversions once its cells
// are spliced: NAND2 + INV is `EQ(Or(EQ(clk,0), EQ(en_l,0)), 0)` in the gensim
// models. That is `clk & en_l`, but the inline-gate matcher below only knows
// the And form, so the gate stayed a derived clock on the netlist side while
// the source side's gate became a Clock_cell (a false REFUTED on a gated clock
// that crosses a definition port). Re-point each clock sink at the canonical
// form: a double inversion is dropped, and an inverted Or of inversions becomes
// the And of their operands (De Morgan). Semantics-preserving; the old cells
// stay for any other reader.
int canonicalize_inverted_clock_gates(hhds::Graph* g) {
  std::vector<hhds::Pin_class> sinks;
  for (auto n : g->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
      for (auto sink : n.inp_sorted_pins()) {  // read-only walk
        if (static_cast<int>(sink.get_port_id()) == static_cast<int>(Ntype::get_sink_pid(op, "clock_pin"))) {
          sinks.push_back(sink);
        }
      }
      continue;
    }
    if (op != Ntype_op::Sub) {
      continue;
    }
    auto def = n.get_subnode_graph();
    auto sio = n.get_subnode_io();
    if (!def || !sio) {
      continue;
    }
    const auto cnames = clock_port_names(def.get(), 0);
    if (livehd::debug::env<"LHD_SIM_CLK_DEBUG">() != nullptr) {
      std::fprintf(stderr, "[icgdbg] %s: child %s clock ports=%zu\n", std::string{g->get_name()}.c_str(), gu::debug_name(n).c_str(), cnames.size());
    }
    if (cnames.empty()) {
      continue;
    }
    absl::flat_hash_set<uint32_t> clk_pids;
    for (const auto& d : sio->get_input_pin_decls()) {
      if (cnames.contains(d.name)) {
        clk_pids.insert(static_cast<uint32_t>(d.port_id));
      }
    }
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      if (clk_pids.contains(static_cast<uint32_t>(sink.get_port_id()))) {
        sinks.push_back(sink);
      }
    }
  }
  int done = 0;
  for (const auto& sink : sinks) {
    const auto old = sink.get_driver_pin();
    hhds::Pin_class d = old;
    for (int hops = 0; hops < 8; ++hops) {
      const auto x = inverted_operand(d);
      if (x.is_invalid()) {
        break;
      }
      if (const auto y = inverted_operand(x); !y.is_invalid()) {
        d = y;  // !!y
        continue;
      }
      if (x.is_const() || gu::is_graph_input_pin(x) || gu::type_op_of(x.get_master_node()) != Ntype_op::Or) {
        break;
      }
      std::vector<hhds::Pin_class> operands;
      bool all_inverted = true;
      for (auto osink : x.get_master_node().inp_sorted_pins()) {  // read-only walk
        for (const auto& od : osink.get_driver_pins()) {
          const auto y = inverted_operand(od);
          if (y.is_invalid()) {
            all_inverted = false;
          }
          operands.push_back(y);
        }
      }
      if (!all_inverted || operands.size() < 2) {
        break;
      }
      auto band = gu::create_typed_node(*g, Ntype_op::And);
      for (const auto& y : operands) {
        y.connect_sink(gu::setup_sink_pid(band, 0));
      }
      d = band.create_driver_pin(0);
      gu::set_bits(d, 1);
      gu::set_unsign(d);
      break;
    }
    if (d == old) {
      continue;
    }
    sink.del_sink(old);
    d.connect_sink(sink);
    ++done;
  }
  return done;
}

}  // namespace

int materialize_inline_clock_gates(hhds::Graph* g, std::string_view from_pass) {
  if (g == nullptr) {
    return 0;
  }
  canonicalize_inverted_clock_gates(g);
  // 1. Every clock SINK (a register's clock_pin, a child's clock port) whose
  //    driver, through 1-bit identity wrappers, is a recognized inline gate.
  //    Collected first: the rewrite below mutates edges.
  struct Hit {
    hhds::Pin_class sink;
    hhds::Pin_class driver;  // what the sink reads today
    hhds::Node_class gate;
    Icg_def_match m;
  };
  std::vector<Hit> hits;
  absl::flat_hash_set<hhds::Class_index> path_nodes;  // gates and the wrappers between them and a rewired sink
  auto consider = [&](const hhds::Pin_class& sink) {
    const auto driver = sink.get_driver_pin();
    auto d = driver;
    std::vector<hhds::Class_index> chain;
    for (int hops = 0; hops < 8 && !d.is_invalid() && !d.is_const() && !gu::is_graph_input_pin(d); ++hops) {
      auto dn = d.get_master_node();
      const auto dop = gu::type_op_of(dn);
      if (livehd::debug::env<"LHD_SIM_CLK_DEBUG">() != nullptr) {
        std::fprintf(stderr, "[icgdbg] %s:   hop %d %s\n", std::string{g->get_name()}.c_str(), hops, gu::debug_name(dn).c_str());
      }
      chain.push_back(dn.get_class_index());
      if (dop == Ntype_op::And || dop == Ntype_op::Or) {
        bool abort = false;
        auto m = match_icg_driver(d, abort, /*allow_parent_cell=*/true);
        if (livehd::debug::env<"LHD_SIM_CLK_DEBUG">() != nullptr) {
          std::fprintf(stderr, "[icgdbg] %s: inline gate %s match=%d abort=%d clk_input=%d\n", std::string{g->get_name()}.c_str(), gu::debug_name(dn).c_str(),
                       m.has_value() ? 1 : 0, abort ? 1 : 0, m.has_value() && gu::is_graph_input_pin(m->clk_in) ? 1 : 0);
        }
        if (m && !abort) {
          hits.push_back({sink, driver, dn, *m});
          path_nodes.insert(chain.begin(), chain.end());
        }
        return;
      }
      if (dop != Ntype_op::Get_mask && dop != Ntype_op::Sext && dop != Ntype_op::Set_mask) {
        return;
      }
      d = gu::first_value_driver(dn);
    }
  };
  for (auto n : g->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
      for (auto sink : n.inp_sorted_pins()) {  // read-only walk
        if (static_cast<int>(sink.get_port_id()) == static_cast<int>(Ntype::get_sink_pid(op, "clock_pin"))) {
          consider(sink);
        }
      }
      continue;
    }
    if (op != Ntype_op::Sub) {
      continue;
    }
    auto def = n.get_subnode_graph();
    auto sio = n.get_subnode_io();
    if (!def || !sio) {
      continue;
    }
    const auto cnames = clock_port_names(def.get(), 0);
    if (livehd::debug::env<"LHD_SIM_CLK_DEBUG">() != nullptr) {
      std::fprintf(stderr, "[icgdbg] %s: child %s clock ports=%zu\n", std::string{g->get_name()}.c_str(), gu::debug_name(n).c_str(), cnames.size());
    }
    if (cnames.empty()) {
      continue;
    }
    absl::flat_hash_set<uint32_t> clk_pids;
    for (const auto& d : sio->get_input_pin_decls()) {
      if (cnames.contains(d.name)) {
        clk_pids.insert(static_cast<uint32_t>(d.port_id));
      }
    }
    for (auto sink : n.inp_sorted_pins()) {  // read-only walk
      if (clk_pids.contains(static_cast<uint32_t>(sink.get_port_id()))) {
        consider(sink);
      }
    }
  }
  if (hits.empty()) {
    return 0;
  }
  // 2. One Clock_cell per gate, every recognized clock sink re-pointed at it.
  absl::flat_hash_map<hhds::Class_index, hhds::Pin_class> cell_of;
  for (const auto& h : hits) {
    auto [it, fresh] = cell_of.try_emplace(h.gate.get_class_index());
    if (fresh) {
      auto cell = gu::create_typed_node(*g, Ntype_op::Clock_cell);
      h.m.clk_in.connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
      h.m.enable_cone.connect_sink(gu::setup_sink_by_name(cell, "en"));
      if (h.m.invert) {
        gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(cell, "invert"));
      }
      it->second = cell.get_driver_pin(0);
      gu::set_bits(it->second, 1);
    }
    auto sink = h.sink;
    sink.del_sink(h.driver);
    it->second.connect_sink(sink);
  }
  // 3. Retire the old gate and its now-unused fan-in, including its enable
  // sampler and polarity logic. Keeping a dead latch leaves its !clk cone as
  // a DATA consumer of the clock; through a parent Clock_cell that cannot be
  // encoded at P=1 even though no observable endpoint uses it. A gate still
  // read as DATA keeps every dependency. Stop at other state, hierarchy and
  // Hotmux obligations, whose checks must survive even without a value reader.
  std::vector<hhds::Node_class> dead;
  for (auto node : g->body().nodes()) {
    if (path_nodes.contains(node.get_class_index())) {
      dead.push_back(node);
    }
  }
  while (!dead.empty()) {
    auto node = dead.back();
    dead.pop_back();
    path_nodes.erase(node.get_class_index());
    const auto op = gu::type_op_of(node);
    if (gu::is_builtin_node(node) || node.has_out_edges() || op == Ntype_op::Hotmux || (Ntype::is_loop_last(op) && op != Ntype_op::Latch)) {
      continue;
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        auto producer = driver.get_master_node();
        if (path_nodes.insert(producer.get_class_index()).second) {
          dead.push_back(producer);
        }
      }
    }
    node.del_node();
  }
  livehd::diag::stat(from_pass, "clock-cell-materialized", "progress")
      .msg("{}: materialized {} inline clock gate(s) as Clock_cell in `{}`", from_pass, cell_of.size(), g->get_name())
      .emit();
  return static_cast<int>(cell_of.size());
}

namespace {

[[nodiscard]] bool same_pin(const hhds::Pin_class& a, const hhds::Pin_class& b) {
  return !a.is_invalid() && !b.is_invalid() && a.get_class_index() == b.get_class_index();
}

// The 1-bit driver of an EXISTING `op` node whose operands are exactly {a, b},
// or an invalid pin when there is none.
//
// WHY THE BUILDERS BELOW REUSE INSTEAD OF MINTING. gate_activation_clocks is
// idempotent by PIN IDENTITY: it decides a clock is already gated by comparing
// the cell's `en` against the enable it just built. A freshly created cone
// matches nothing, so a second lowering of the same graph wrapped an
// already-gated clock in another Clock_cell (and orphaned the cone it had
// speculatively built) -- a nested gate chain whose structural digest differs
// between a once- and twice-lowered build of the same source.
[[nodiscard]] hhds::Pin_class existing_binop(Ntype_op op, const hhds::Pin_class& a, const hhds::Pin_class& b) {
  if (a.is_invalid() || b.is_invalid()) {
    return hhds::Pin_class{};
  }
  for (const auto& e : a.out_edges()) {
    auto n = e.sink.get_master_node();
    if (gu::type_op_of(n) != op) {
      continue;
    }
    const auto ins = gu::inp_sink_drivers(n);
    if (ins.size() != 2) {
      continue;
    }
    if (!((same_pin(ins[0].driver, a) && same_pin(ins[1].driver, b)) || (same_pin(ins[0].driver, b) && same_pin(ins[1].driver, a)))) {
      continue;
    }
    // A wider result over the same two operands is design data, not this
    // pass's boolean shape, and must not be narrowed into an enable.
    if (auto out = n.create_driver_pin(0); gu::bits_of(out) == 1) {
      return out;
    }
  }
  return hhds::Pin_class{};
}

[[nodiscard]] hhds::Pin_class logical_not1(hhds::Graph* g, const hhds::Pin_class& a) {
  auto zero = gu::create_const(*g, *Dlop::create_integer(0));
  if (auto found = existing_binop(Ntype_op::EQ, a, zero); !found.is_invalid()) {
    return found;
  }
  auto eq = gu::create_typed_node(*g, Ntype_op::EQ);
  a.connect_sink(livehd::graph_util::setup_sink_pid(eq, 0));
  zero.connect_sink(livehd::graph_util::setup_sink_pid(eq, 0));
  auto out = eq.create_driver_pin(0);
  gu::set_bits(out, 1);
  return out;
}

[[nodiscard]] hhds::Pin_class nonzero1(hhds::Graph* g, const hhds::Pin_class& a) {
  if (a.is_invalid() || a.is_const() || gu::bits_of(a) <= 1) {
    return a;
  }
  return logical_not1(g, logical_not1(g, a));
}

[[nodiscard]] hhds::Pin_class logical_and1(hhds::Graph* g, const hhds::Pin_class& a, const hhds::Pin_class& b) {
  if (a.is_invalid()) {
    return b;
  }
  if (b.is_invalid()) {
    return a;
  }
  if (auto found = existing_binop(Ntype_op::And, a, b); !found.is_invalid()) {
    return found;
  }
  auto op = gu::create_typed_node(*g, Ntype_op::And);
  a.connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  b.connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  auto out = op.create_driver_pin(0);
  gu::set_bits(out, 1);
  return out;
}

[[nodiscard]] hhds::Pin_class logical_or1(hhds::Graph* g, const hhds::Pin_class& a, const hhds::Pin_class& b) {
  if (a.is_invalid()) {
    return b;
  }
  if (b.is_invalid()) {
    return a;
  }
  if (auto found = existing_binop(Ntype_op::Or, a, b); !found.is_invalid()) {
    return found;
  }
  auto op = gu::create_typed_node(*g, Ntype_op::Or);
  a.connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  b.connect_sink(livehd::graph_util::setup_sink_pid(op, 0));
  auto out = op.create_driver_pin(0);
  gu::set_bits(out, 1);
  return out;
}

[[nodiscard]] hhds::Pin_class materialize_reset_expr(hhds::Graph* g, const Reset_expr& expr, const absl::flat_hash_map<uint32_t, hhds::Pin_class>& bound) {
  if (expr.kind == Reset_expr::Kind::Const) {
    return gu::create_const(*g, *Dlop::create_integer(expr.value ? 1 : 0));
  }
  if (expr.kind == Reset_expr::Kind::Port) {
    auto asserted = nonzero1(g, bound.at(expr.port_id));
    return expr.value ? logical_not1(g, asserted) : asserted;
  }
  hhds::Pin_class acc;
  for (const auto& c : expr.children) {
    auto pin = materialize_reset_expr(g, c, bound);
    acc = (expr.kind == Reset_expr::Kind::Or) ? logical_or1(g, acc, pin) : logical_and1(g, acc, pin);
  }
  return acc;
}

}  // namespace

int gate_activation_clocks(hhds::Graph* g, std::string_view from_pass, Clock_port_cache& cache) {
  if (g == nullptr) {
    return 0;
  }

  std::vector<hhds::Node_class> instances;
  for (auto n : g->body().nodes()) {
    if (gu::type_op_of(n) == Ntype_op::Sub) {
      instances.push_back(n);
    }
  }

  int done = 0;
  for (const auto& inst : instances) {
    auto def = inst.get_subnode_graph();
    auto io = inst.get_subnode_io();
    if (!def || !io) {
      continue;
    }

    absl::flat_hash_map<uint32_t, std::string> names;
    absl::flat_hash_map<uint32_t, hhds::Pin_class> bound;
    for (const auto& d : io->get_input_pin_decls()) {
      names.emplace(static_cast<uint32_t>(d.port_id), d.name);
    }
    for (auto sink : inst.inp_sorted_pins()) {  // read-only walk
      // A compact-loop carry has a seed and a previous-ordinal self edge.
      // Only the external binding supplies the activation/clock interface.
      for (auto driver : sink.get_driver_pins()) {
        if (inst.is_loop_subnode() && driver.get_master_node() == inst) {
          continue;
        }
        bound.emplace(static_cast<uint32_t>(sink.get_port_id()), driver);
      }
    }

    // A multi-stage callee follows its tokens (in-flight ones
    // complete, each state register loads under its own token valid), so the
    // whole-callee gate, which would freeze them, applies only to a callee
    // with no value past cycle 0 (the single-stage freeze, ruling 2026-11-25).
    if (def->get_input_node().attr(livehd::attrs::stage_tokens).has()) {
      continue;
    }

    hhds::Pin_class guard;
    for (const auto& [pid, name] : names) {
      if (name == "__valid") {
        if (auto it = bound.find(pid); it != bound.end()) {
          guard = it->second;
        }
        break;
      }
    }
    if (guard.is_invalid()) {
      continue;
    }
    if (guard.is_known_true()) {
      continue;
    }
    // An unconditional child inside an activation-capable definition receives
    // that definition's own __valid input. Its parent boundary already gates
    // the root clock (and opens it for reset), so wrapping every forwarded
    // occurrence only builds redundant nested Clock_cells. A genuinely local
    // path guard is an And/Mux cone and does not reduce to this input root.
    // A multi-stage parent is not gated itself, so its own __valid does not
    // stop the root clock there: such a child is gated here.
    const auto [guard_root, inverted] = control_root(guard);
    if (!inverted && !guard_root.is_invalid() && gu::is_graph_input_pin(guard_root) && gu::pin_name_of(guard_root) == "__valid"
        && !g->get_input_node().attr(livehd::attrs::stage_tokens).has()) {
      continue;
    }

    const auto& clocks = clock_input_interface(def, cache);
    std::vector<uint32_t> clock_ports(clocks.ports.begin(), clocks.ports.end());
    std::sort(clock_ports.begin(), clock_ports.end());
    if (!clocks.complete) {
      // Fail LOUD, never by omission: this phase replaced tolg's name-based
      // gate, so an instance we decline to gate here is one whose state
      // advances on every cycle while __valid is false -- a silent miscompile
      // in both the emitted RTL and sim, not a missed optimization.
      livehd::diag::err(from_pass, "activation-clock-structural", "time")
          .msg("conditional instance `{}` in `{}` has state whose clock cone is not reducible to a declared input", gu::debug_name(inst), g->get_name())
          .hint(
              "activation gating can only withhold a clock that reaches the callee through one of its input ports; an "
              "internally derived clock, a body-less callee or a mutually instantiating pair leaves nothing to gate")
          .emit();
      continue;
    }
    if (clock_ports.empty()) {
      continue;  // analyzed and stateless: nothing inside takes an edge, so there is nothing to withhold
    }

    if (!clocks.resets_complete) {
      livehd::diag::err(from_pass, "activation-reset-structural", "time")
          .msg("conditional instance `{}` in `{}` has reset state whose reset cone is not reducible to a declared input", gu::debug_name(inst), g->get_name())
          .hint("make the callee's synchronous reset derive from input ports via boolean logic (or/and/not)")
          .emit();
      continue;
    }
    const auto port_name = [&](uint32_t pid) -> std::string {
      if (const auto it = names.find(pid); it != names.end()) {
        return it->second;
      }
      return std::to_string(pid);
    };
    // Validate every domain before creating gates or rewiring the instance.
    // A clear reopens the gate exactly like reset. State on
    // `reset`, on `reset | clear`, on `reset | other_clear` or on a clear
    // only (the synchronous clear of an async register) share one domain:
    // once the clear terms are set aside, every binding must be the same
    // reset (or nothing). The gate then opens on the union, which only lets
    // state see the edge during a clear (or reset) it does not take -- the
    // 2026-11-25 ruling for reset. Two genuinely different resets stay
    // ambiguous.
    const auto& clear_terms = clocks.clear_terms;
    const auto only_by_clears = [&](const std::vector<Reset_expr>& resets) {
      const auto is_clear = [&](const Reset_expr& e) { return std::binary_search(clear_terms.begin(), clear_terms.end(), e); };
      std::optional<Reset_expr> base;
      for (const auto& b : resets) {
        std::vector<Reset_expr> rest;
        if (b.kind == Reset_expr::Kind::Or) {
          for (const auto& c : b.children) {
            if (!is_clear(c)) {
              rest.push_back(c);
            }
          }
        } else if (!is_clear(b)) {
          rest.push_back(b);
        }
        if (rest.empty()) {
          continue;
        }
        auto r = make_reset_combine(Reset_expr::Kind::Or, std::move(rest));
        if (!base) {
          base = std::move(r);
        } else if (*base != r) {
          return false;
        }
      }
      return true;
    };
    std::map<uint32_t, Reset_expr> domain_reset;
    bool valid = true;
    for (const auto& [clock, resets] : clocks.resets) {
      Reset_expr rexpr = resets.front();
      if (resets.size() > 1) {
        auto all = make_reset_combine(Reset_expr::Kind::Or, resets);
        if (!only_by_clears(resets)) {
          livehd::diag::err(from_pass, "activation-reset-ambiguous", "time")
              .msg("conditional instance `{}` in `{}` clocks state with independent reset bindings on port `{}`", gu::debug_name(inst), g->get_name(),
                   port_name(clock))
              .hint("use a distinct clock port per reset domain for conditional activation")
              .emit();
          valid = false;
          break;
        }
        rexpr = std::move(all);
      }
      std::vector<uint32_t> rports;
      collect_reset_ports(rexpr, rports);
      domain_reset.emplace(clock, std::move(rexpr));
      for (const auto rpid : rports) {
        const auto rit = bound.find(rpid);
        if (rit == bound.end() || rit->second.is_invalid()) {
          livehd::diag::err(from_pass, "activation-reset-unbound", "time")
              .msg("conditional instance `{}` in `{}` leaves its reset input `{}` unbound", gu::debug_name(inst), g->get_name(), port_name(rpid))
              .emit();
          valid = false;
          break;
        }
      }
      if (!valid) {
        break;
      }
    }
    if (!valid) {
      continue;
    }

    // A parent clock may run for several clients (e.g. integerBusy or fpBusy).
    // A dependency on this child's guard cannot establish that its clock stops
    // when the guard is false. Compare the actual gate enable below.
    const auto active = nonzero1(g, guard);
    for (const auto pid : clock_ports) {
      const auto bit = bound.find(pid);
      if (bit == bound.end() || bit->second.is_invalid()) {
        continue;
      }
      auto enable = active;
      if (const auto domain = domain_reset.find(pid); domain != domain_reset.end()) {
        const auto& rexpr = domain->second;
        if (rexpr.kind == Reset_expr::Kind::Const && rexpr.value) {
          enable = gu::create_const(*g, *Dlop::create_integer(1));
        } else {
          auto asserted = materialize_reset_expr(g, rexpr, bound);
          enable = logical_or1(g, active, asserted);
        }
      }

      // Idempotence without confusing a design-authored gate for this one:
      // only an existing cell carrying this exact activation/reset enable is
      // considered already inserted. Any other Clock_cell is wrapped, so the
      // two independent enables compose down the clock net.
      auto current = bit->second;
      if (!gu::is_graph_input_pin(current) && !current.is_const() && gu::type_op_of(current.get_master_node()) == Ntype_op::Clock_cell
          && same_pin(gu::get_driver_of_sink_name(current.get_master_node(), "en"), enable)) {
        continue;
      }

      auto cell = gu::create_typed_node(*g, Ntype_op::Clock_cell);
      current.connect_sink(gu::setup_sink_by_name(cell, "clk_ref"));
      gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(cell, "div"));
      enable.connect_sink(gu::setup_sink_by_name(cell, "en"));
      gu::create_const(*g, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_by_name(cell, "invert"));
      auto out = cell.create_driver_pin(0);
      gu::set_bits(out, 1);

      // SNAPSHOT: the body drops the edge it is standing on and adds another.
      for (auto sink : inst.inp_pins_snapshot()) {
        if (static_cast<uint32_t>(sink.get_port_id()) != pid) {
          continue;
        }
        sink.del_sink(sink.get_driver_pin());  // the port's one driver
        out.connect_sink(sink);
        break;
      }
      ++done;
    }
  }

  if (done > 0) {
    livehd::diag::stat(from_pass, "activation-clock-gated", "progress")
        .msg("{}: gated {} conditionally-called instance clock port(s) in `{}`", from_pass, done, g->get_name())
        .emit();
  }
  return done;
}

// Classify a CLOCK DRIVER PIN against an explicit edge policy.
//
// This IS the flop branch of `commit_class_of`, factored out rather than
// transcribed, so a cell whose clock lives PER PORT -- a `Memory` -- resolves
// its root net, its ICG gating and its cone inversion through exactly the same
// code a flop does.  `rising_policy` is the cell's own edge declaration
// (`!posclk_is_false(n)` for a flop); an inversion in the cone or an inverted
// ICG clock flips it, as it does for a flop.
std::optional<Commit_class> commit_class_of_clock(const hhds::Pin_class& clk_in, bool rising_policy, const Design_clocks* clocks) {
  std::optional<Design_clocks> owned;
  if (clocks == nullptr) {
    if (clk_in.is_invalid()) {
      return std::nullopt;  // no node to take a graph from
    }
    owned.emplace(clk_in.get_graph());
    clocks = &*owned;
  }
  {
    Commit_class cc;
    auto clk = clk_in;
    bool clk_inverted = false;
    if (clk.is_invalid()) {
      // Implicitly clocked: a real class on the module clock, NOT "unresolvable".
      cc.implicit_clock = true;
      cc.role = Net_role::Clock;
    } else {
      // An ICG cone (`clk & en`) commits on its CLOCK operand's edge, gated by
      // the enables -- so its commit CLASS is the clock's, and the enables are
      // data that the M8 lowering folds into the flop's `enable`. Without this
      // the And node itself becomes the "net" and the flop looks like a second
      // clock domain, which is what made the canonical ICG refuse.
      if (auto icg = resolve_icg(clk, *clocks)) {
        cc.net = icg->clock;
        cc.role = Net_role::Clock;
        cc.rising = rising_policy;
        if (icg->clock_inverted) {
          cc.rising = !cc.rising;  // `~clk & en`: gated, and on the FALLING edge
        }
        return cc;
      }
      const Phase ph = resolve_phase(clk);
      cc.net = ph.net;
      if (cc.net.is_invalid()) {
        return std::nullopt;
      }
      // AN INVERSION IN THE CLOCK CONE IS A NEGEDGE. `always @(posedge ~clk)`
      // and `wire nclk = ~clk; always @(posedge nclk)` are the SAME machine as
      // `always @(negedge clk)`, and resolve_phase already walks the Not — but
      // this branch used to keep only `.net` and take the edge from the
      // `posclk` pin alone, so the inversion was invisible. That made the whole
      // negedge story SPELLING-DEPENDENT: the pin form was slotted correctly
      // while the cone form was reported as "no negedge state, one clock net",
      // skipped, and then (a) falsely PROVEN against a real posedge design and
      // (b) falsely REFUTED against the identical negedge design, because
      // pass.single_edge lowered only one side into a 2-slot time base.
      // The yosys reader hides this (its `proc` folds `~clk` into
      // CLK_POLARITY=0 before we ever see a cone); the slang reader does not.
      clk_inverted = ph.inverted;
      // A flop's clock_pin cone IS a clock by definition of the pin — even a
      // derived one (an ICG output). The role says "this is timing, not data".
      cc.role = Net_role::Clock;
    }
    cc.rising = rising_policy;  // the cell's edge policy (a flop's `posclk`)
    if (clk_inverted) {
      cc.rising = !cc.rising;  // ...and an inverted clock flips it again
    }
    return cc;
  }
}

std::optional<Commit_class> commit_class_of(const hhds::Node_class& n, const Design_clocks* clocks) {
  const auto op = gu::type_op_of(n);
  if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Latch) {
    return std::nullopt;
  }
  std::optional<Design_clocks> owned;
  if (clocks == nullptr) {
    owned.emplace(n.get_graph());
    clocks = &*owned;
  }

  if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
    return commit_class_of_clock(gu::get_driver_of_sink_name(n, "clock_pin"), !posclk_is_false(n), clocks);
  }

  // A latch gated by `<clock> & <data>` -- minion's prim_phase_pair shape,
  // `always_latch if (!clk && lo_en) q <= d`. Its window is the clock's, so its
  // COMMIT CLASS is the clock's edge; the data operands are an ordinary enable.
  // Without this the whole cone resolves to the And node, the latch classifies
  // as DATA-gated, and the lowering leaves the CLOCK being read as data in the
  // enable (evaluated once per sub-step against a free input) -- and, with no
  // Clock-role element left in the design, the retyped flop comes out with no
  // clock at all (`always @(posedge 'hx)`).
  if (auto icg = resolve_icg(gu::get_driver_of_sink_name(n, "enable"), *clocks)) {
    Commit_class cc;
    cc.net = icg->clock;
    cc.role = Net_role::Clock;
    // Transparent while the gate is asserted, so it COMMITS when the gate
    // deasserts: gated on `!clk` (inverted) => commits on the clock's RISE.
    cc.rising = icg->clock_inverted;
    if (posclk_is_false(n)) {
      cc.rising = !cc.rising;  // active-LOW enable polarity flips it again
    }
    return cc;
  }

  const Phase ph = latch_phase(n);
  if (ph.net.is_invalid()) {
    return std::nullopt;
  }
  Commit_class cc;
  cc.net = ph.net;
  // Transparent while the enable is asserted, so it COMMITS when the enable
  // deasserts: an active-HIGH enable commits on the net's FALL, an active-LOW
  // (inverted) one on its RISE.
  cc.rising = ph.inverted;
  cc.role = clocks->is_clock(ph.net) ? Net_role::Clock : Net_role::Data;
  return cc;
}

Single_edge_need needs_single_edge(hhds::Graph* g, const Design_clocks* clocks) {
  Single_edge_need need;
  if (g == nullptr) {
    return need;
  }
  std::optional<Design_clocks> owned;
  if (clocks == nullptr) {
    owned.emplace(g);
    clocks = &*owned;
  }

  // A control cone whose first clock operator is a `Clock_cell`: the same
  // test build_plan uses to send an element down the Clock_cell fold.
  const auto through_clock_cell = [](const hhds::Pin_class& control) {
    if (control.is_invalid()) {
      return false;
    }
    const auto cr = control_root(control, /*stop_at_clock_cell=*/true);
    return !cr.net.is_invalid() && !gu::is_graph_input_pin(cr.net) && !cr.net.is_const() && gu::type_op_of(cr.net.get_master_node()) == Ntype_op::Clock_cell;
  };
  absl::flat_hash_set<std::string> clock_nets;
  for (auto n : g->body().nodes()) {
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Latch) {
      ++need.n_latches;
      if (through_clock_cell(gu::get_driver_of_sink_name(n, "enable"))) {
        ++need.n_clock_cell_gated;
      }
      continue;
    }
    if (op == Ntype_op::Memory) {
      {
        const auto stride = static_cast<uint32_t>(Ntype::Memory_port_stride);
        const auto clock_pid = static_cast<uint32_t>(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin"));
        for (const auto& e : gu::inp_sink_drivers(n)) {
          if (static_cast<uint32_t>(e.get_port_id()) % stride == clock_pid && through_clock_cell(e.driver)) {
            ++need.n_clock_cell_gated;
          }
        }
      }
      // A memory written on the FALLING edge owes the pass a lowering exactly
      // as a negedge flop does: LEC's encoder and pass.lean model a rising
      // memory only. Judged per clocked port through the same commit-class
      // call a flop uses, so an inversion in the clock CONE counts too, not
      // just the `posclk` pin. A MIXED memory (`Memory_posclk_mixed`) is not
      // counted: it is refused by name downstream and opted back in there.
      const auto pc = gu::get_driver_of_sink_name(n, "posclk");
      if (pc.is_const() && gu::const_of(pc).is_just_i64() && gu::const_of(pc).to_just_i64() == Ntype::Memory_posclk_mixed) {
        continue;
      }
      const bool rising_policy = !pc.is_known_false();
      const auto stride = static_cast<uint32_t>(Ntype::Memory_port_stride);
      const auto clock_pid = static_cast<uint32_t>(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin"));
      bool clocked = false;
      bool falls = false;
      for (const auto& e : gu::inp_sink_drivers(n)) {
        if (static_cast<uint32_t>(e.get_port_id()) % stride != clock_pid) {
          continue;
        }
        clocked = true;
        if (auto cc = commit_class_of_clock(e.driver, rising_policy, clocks); cc && !cc->rising) {
          falls = true;
        }
      }
      if (falls || (!clocked && !rising_policy)) {
        ++need.n_negedge_mems;
      }
      continue;
    }
    if (op != Ntype_op::Flop && op != Ntype_op::Fflop) {
      continue;
    }
    // Count a negedge from the COMMIT CLASS, not from the `posclk` pin. The two
    // differ whenever the inversion lives in the clock CONE rather than on the
    // pin (`always @(posedge ~clk)`, which the slang reader keeps as a cone
    // while yosys folds it into CLK_POLARITY=0). Reading the pin alone made the
    // whole trigger spelling-dependent: the same design was normalized or
    // skipped depending on which reader produced it.
    if (resolve_icg(gu::get_driver_of_sink_name(n, "clock_pin"), *clocks)) {
      ++need.n_icg_flops;
    }
    if (through_clock_cell(gu::get_driver_of_sink_name(n, "clock_pin"))) {
      ++need.n_clock_cell_gated;
    }
    if (auto cc = commit_class_of(n, clocks)) {
      clock_nets.insert(cc->net_key());
      if (!cc->rising) {
        ++need.n_negedge_flops;
      }
    } else if (posclk_is_false(n)) {
      ++need.n_negedge_flops;  // unresolvable cone, but the pin still says negedge
    }
  }
  need.n_clock_nets = static_cast<int>(clock_nets.size());

  std::string why;
  if (need.n_latches > 0) {
    why = std::to_string(need.n_latches) + " latch cell(s)";
  }
  if (need.n_negedge_flops > 0) {
    why += (why.empty() ? "" : ", ") + std::to_string(need.n_negedge_flops) + " negedge flop(s)";
  }
  if (need.n_negedge_mems > 0) {
    why += (why.empty() ? "" : ", ") + std::to_string(need.n_negedge_mems) + " negedge memory(ies)";
  }
  if (need.n_icg_flops > 0) {
    why += (why.empty() ? "" : ", ") + std::to_string(need.n_icg_flops) + " gated-clock flop(s)";
  }
  if (need.n_clock_cell_gated > 0) {
    why += (why.empty() ? "" : ", ") + std::to_string(need.n_clock_cell_gated) + " Clock_cell-gated element(s)";
  }
  if (need.n_clock_nets >= 2) {
    why += (why.empty() ? "" : ", ") + std::to_string(need.n_clock_nets) + " clock nets";
  }
  need.needed = !why.empty();
  need.why = std::move(why);
  return need;
}

bool check(hhds::Graph* g) {
  if (g == nullptr) {
    return true;
  }
  std::vector<hhds::Node_class> latches;
  for (auto n : g->body().nodes()) {
    if (gu::type_op_of(n) == Ntype_op::Latch) {
      latches.push_back(n);
    }
  }
  if (latches.empty()) {
    return true;  // the overwhelmingly common case: pay nothing
  }

  // Rule C compares COMMIT CLASSES through the public API — the same call M4
  // (LEC) and M5 (sim) use — so there is exactly one notion of "when does this
  // element commit" in the tree rather than a checker-private copy that can
  // drift from what the back ends believe.
  absl::flat_hash_map<hhds::Class_index, Commit_class> cc_of;
  for (const auto& l : latches) {
    if (auto cc = commit_class_of(l)) {
      cc_of.emplace(l.get_class_index(), *cc);
    }
  }

  const std::string gname{g->get_name()};
  bool ok = true;

  auto reject = [&](std::string_view rule, const std::string& msg, std::string_view hint) {
    ok = false;
    livehd::diag::err("pass.latch", "latch-contract", "unsupported")
        .msg("module `{}` violates the latch contract ({}): {}", gname, rule, msg)
        .hint(hint)
        .emit();
  };

  for (const auto& l : latches) {
    const auto self_ix = l.get_class_index();

    // ---- rule A: the ENABLE may not depend on this latch's own Q ------------
    // A self-timed gate: the latch closes itself. There is no "closing edge" to
    // commit at that is independent of the value being committed, so the
    // commit-class model has nothing to key on.
    {
      absl::flat_hash_set<hhds::Class_index> hit;
      comb_reach(gu::get_driver_of_sink_name(l, "enable"), hhds::Node_class{}, hit);
      if (hit.contains(self_ix)) {
        reject("rule A, self-timed gate", "latch `" + latch_label(l) + "` derives its own enable from its own Q",
               "a latch whose gate closes itself has no commit edge independent of the value it commits, so the "
               "flop-with-enable model cannot represent it; drive the enable from a signal that does not depend on "
               "this latch");
        continue;  // its D-cone findings would be noise on top of this
      }
    }

    // ---- rule B: D may not depend on this latch's own Q --------------------
    // Transparent self-update — a real latch would oscillate/settle inside the
    // window, which is exactly the timing the abstraction discards. The hold
    // mux tolg synthesizes is exempted (see comb_reach).
    //
    // B and C ask what the latch passes WHILE OPEN, so they walk its transparent
    // arm. A hold mux in either reader spelling -- the don't-care `'x`, or the
    // KNOWN constant `yosys.setundef=zero` leaves -- selects its hold arm only on
    // the shut phase (latch_transparent_arm proves that before it peels), so its
    // selector reads nothing the open latch passes. Walked raw, the selector of
    // a preview latch on a gated clock (`Ror(clk & el) ? 0 : nxt`) reached the
    // gate's enable latch `el`, which shares its commit edge, and rule C refused
    // CORE-ET's prim_clk_gate + preview register file at compile.
    {
      absl::flat_hash_set<hhds::Class_index> hit;
      auto d_open = latch_transparent_arm(l);
      if (d_open.is_invalid()) {
        d_open = gu::get_driver_of_sink_name(l, "din");
      }
      // A bit-blasted WIDE latch: its bit of the word is the open arm under the
      // same bit-select wrappers, whose other operands are constants -- so the
      // arm's cone is the bit's cone.
      if (const auto hp = latch_hold_path(l)) {
        d_open = hp->value;
      }
      // A hold mux holds nothing while the latch is open. One that never closes
      // (`if (en) q = d; q[7:4] = c;` writes some bits every time) has no other
      // phase, so there the hold arm is a loop as well.
      const auto en = gu::get_driver_of_sink_name(l, "enable");
      const bool never_closes = en.is_invalid() || (en.is_const() && (posclk_is_false(l) ? en.is_known_false() : en.is_known_true()));
      const auto q = l.get_driver_pin(0);
      const bool unwritten = !q.is_invalid() && !d_open.is_invalid() && d_open.get_class_index() == q.get_class_index();
      comb_reach(d_open, never_closes && !unwritten ? hhds::Node_class{} : l, hit);
      if (hit.contains(self_ix)) {
        reject("rule B, transparent self-update", "latch `" + latch_label(l) + "` has a combinational path from its Q back to its own D",
               "while the window is open a real latch would re-evaluate this path continuously; the "
               "commit-at-closing-edge model evaluates it once, so the two disagree. Break the loop with a second "
               "state element (a master/slave pair on OPPOSITE phases is fine)");
        continue;
      }

      // ---- rule C: no comb path between SIMULTANEOUSLY transparent latches --
      // This is where time borrowing lives: if two latches are open at the same
      // time, logic can straddle the boundary between them and the "cycle" a
      // value lands in stops being well defined. A master/slave pair sits on
      // OPPOSITE parities of the same net and is ACCEPTED — that is the whole
      // reason phases are resolved to a root net instead of compared per-node.
      //
      // THE PATH ALSO HAS TO BE LIVE WHILE THIS LATCH IS OPEN. Borrowing needs
      // the other latch to MOVE what this one is passing, and over this
      // latch's window its enable root sits at a fixed level by definition. So
      // a value that reaches `d_open` only THROUGH that root is fixed for the
      // whole window, and the other latch cannot move it. `hit_open` is the
      // same walk with that one pin as a leaf.
      //
      // It discharges exactly one shape, and keeps everything else: every mux
      // and hotmux arm, every control, the don't-cares and the default are
      // still walked, so a control that selects on anything but the window
      // root still reports, and so does a data arm. CORE-ET's
      // `prim_clk_gate` + `prim_rf_1r1w_diff_preview` pair is the case —
      // measured there, the preview latch's whole din cone reaches the gate's
      // enable latch ONLY through the gated clock, which is its own window
      // root. Without this it is refused for a dependency it cannot observe.
      //
      // Computed once per latch and only when a pair would otherwise be
      // refused, so the ordinary design pays nothing.
      std::optional<absl::flat_hash_set<hhds::Class_index>> hit_open;
      for (const auto& other : latches) {
        const auto other_ix = other.get_class_index();
        if (other_ix == self_ix || !hit.contains(other_ix)) {
          continue;
        }
        // Same net AND same committing edge => their windows are open together.
        // An UNRESOLVED cone (absent from the map) is never claimed to be
        // simultaneous: the check can fail to fire, never fire spuriously.
        auto a_it = cc_of.find(self_ix);
        auto b_it = cc_of.find(other_ix);
        if (a_it == cc_of.end() || b_it == cc_of.end()) {
          continue;
        }
        if (a_it->second.net.get_class_index() != b_it->second.net.get_class_index() || a_it->second.rising != b_it->second.rising) {
          continue;  // opposite phase (master/slave): the point of the whole walk
        }
        if (!hit_open) {
          hit_open.emplace();
          const auto wroot = resolve_phase(sink_driver_hier(l, "enable"), /*stop_at_clock_cell=*/true).net;
          if (wroot.is_invalid()) {
            *hit_open = hit;  // no root to pin: nothing is discharged, refuse as before
          } else {
            comb_reach(d_open, l, *hit_open, wroot);
          }
        }
        if (!hit_open->contains(other_ix)) {
          continue;  // every path runs through the window root: fixed while this latch is open
        }
        reject(
            "rule C, simultaneously-transparent pair",
            "latches `" + latch_label(other) + "` and `" + latch_label(l) + "` are transparent at the SAME time and there is a combinational path between them",
            "both windows are open together, so logic straddles the boundary and the cycle a value lands in is "
            "not well defined (this is time borrowing, which is out of scope). Put the two latches on OPPOSITE "
            "phases of the gate, as a master/slave pair does");
        break;  // one report per latch is enough to act on
      }
    }
  }

  return ok;
}

}  // namespace livehd::latch_contract
