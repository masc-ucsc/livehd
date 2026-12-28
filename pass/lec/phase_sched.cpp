// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "phase_sched.hpp"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "cell.hpp"
#include "debug_env.hpp"
#include "hash_util.hpp"
#include "inline_sub.hpp"
#include "latch_contract.hpp"
#include "node_util.hpp"

namespace livehd::lec {

namespace gu = livehd::graph_util;
namespace lc = livehd::latch_contract;

// box_node_key lives in encode.cpp (one definition, shared identity).
std::string box_node_key(const hhds::Node_class& n);
std::string box_node_key(const hhds::Occurrence_node& n);
// clock_input_bit lives in encode.cpp too: the SAME bit walk the encoder's
// Clk_root keys a clock by, so a root here and a clock there agree on identity.
std::optional<std::pair<std::string, int>> clock_input_bit(const hhds::Occurrence_pin& driver);

const char* phase_name(Phase p) {
  switch (p) {
    case Phase::Close_low : return "close_low";
    case Phase::Rise      : return "rise";
    case Phase::Close_high: return "close_high";
    case Phase::Fall      : return "fall";
  }
  return "?";
}

namespace {

bool posclk_is_false(const hhds::Occurrence_node& n) {
  auto pc = lc::sink_driver_hier(n, "posclk");
  return pc.is_known_false();
}

// A resolved clock cone: the ROOT net it hangs off, the accumulated edge parity,
// and every enable collected along a CHAIN of gates.
//
// Chains matter and are not hypothetical: `phase_clock_gate_chain` gates the
// gate. `latch_contract::clock_op_of` canonicalizes straight to the reference
// clock, which is right for a commit CLASS but would silently drop the inner
// cell's enable here, so this walker steps one cell at a time
// (`control_root(..., stop_at_clock_cell=true)`).
struct Clock_chain {
  hhds::Occurrence_pin root;  // invalid => unresolved / implicit
  bool inverted = false;      // edge parity accumulated from cone inversions
  // The ACTIVE-LOW gate flavour (`clk | ~en_latch`) latches its enable while the
  // reference clock is HIGH, so the guard must be sampled before the FALL. It
  // does NOT change any consumer's edge (see Icg_cone::invert).
  bool guard_before_fall = false;
  bool gated = false;                        // at least one enable was collected
  bool refused = false;                      // a div != 1 (or a cycle) was hit
  std::string why;                           // refusal text
  std::vector<hhds::Occurrence_pin> guards;  // enables to AND into the commit condition
  // Original inline-gate enables before ICG-specific transparent-arm peeling.
  // A latch whose own window is `clk & held_en` consumes held_en LIVE; replacing
  // it with the ICG latch's transparent input samples the wrong half-period.
  std::vector<hhds::Occurrence_pin> live_guards;
  // Data qualifiers of the latch window, separate from the clock gate chain.
  std::vector<hhds::Occurrence_pin> window_guards;
  // WHICH BIT of a multi-bit root input the chain lands on, as a key suffix:
  // "" for bit 0 (and for any 1-bit input), "[b]" for bit b, and a per-cone
  // "[?id]" when the bit walk cannot tell (never assume bit 0 -- that is the
  // conflation this exists to stop). control_root follows a bit select to the
  // WHOLE input, so without it clks[0] and clks[1] were one root `clks`.
  std::string root_bit;
  // The same bit as a number when it is DECIDED (-1 = a 1-bit input, or a bit
  // the walk could not tell -- `root_bit` then holds the "[?id]" key).
  int root_bit_index = -1;
};

// A sampled guard belongs to an exact enable pin occurrence. A bounded
// structural description is not an identity: deeper cones can share its
// prefix while reading different inputs or state, so storing them under one
// key makes the last cone control every consumer. Even an unbounded operator
// tree would need each state cut's identity and the pin's width/sign semantics.
// Across the miter, differently named guard cuts are safe: each is sampled
// before it is consumed, so its power-on value is never observed. Within one
// design, consumers of the same pin still share their sampled guard.
std::string cone_identity(const hhds::Occurrence_pin& pin) {
  if (pin.is_invalid()) {
    return "-";
  }
  if (pin.is_const()) {
    return "k:" + gu::const_of(pin).to_string();
  }
  return box_node_key(pin.get_master_node()) + ":p" + std::to_string(static_cast<int>(pin.get_port_id()));
}

Clock_chain resolve_chain(hhds::Occurrence_pin clk, const lc::Design_clocks& clocks, int depth = 0);

// Is `p` a path that reaches a real clock? Used to pick the clock operand of an
// inline `<clock> & <enables>` cone: BOTH operands are ordinary nets, so "is it
// an input?" cannot tell them apart -- getting that backwards classifies the
// ENABLE as the clock and produces no gating at all (measured, see resolve_icg).
bool reaches_clock(const hhds::Occurrence_pin& p, const lc::Design_clocks& clocks, int depth) {
  if (depth >= 6) {
    return false;
  }
  const auto cr = lc::control_root(p, /*stop_at_clock_cell=*/true);
  if (cr.net.is_invalid()) {
    return false;
  }
  if (clocks.is_clock(cr.net)) {
    return true;
  }
  if (gu::is_graph_input_pin(cr.net) || cr.net.is_const()) {
    return false;
  }
  auto n = cr.net.get_master_node();
  const auto op = gu::type_op_of(n);
  if (op == Ntype_op::Clock_cell) {
    return true;  // a gate's output is a clock by construction
  }
  if (op != Ntype_op::And) {
    return false;
  }
  // Every operand of the And, per sink pin and then per driver of that pin. The
  // SORTED reader is required: the raw inp_pins() drops port 0, and port 0 is
  // exactly where `clk & en` parks its first operand -- losing it would answer
  // "does not reach a clock" for a net that plainly does. `return` leaves the
  // whole function, so nesting the walk does not change what it exits.
  for (auto sink : n.inp_sorted_pins()) {
    for (auto driver : sink.get_driver_pins()) {
      if (!driver.is_const() && reaches_clock(driver, clocks, depth + 1)) {
        return true;
      }
    }
  }
  return false;
}

Clock_chain resolve_chain(hhds::Occurrence_pin clk, const lc::Design_clocks& clocks, int depth) {
  Clock_chain ch;
  constexpr int max_hops = 16;
  if (depth >= max_hops) {
    ch.refused = true;
    ch.why = "is clocked through a nested clock chain beyond the phase scheduler's hop limit";
    return ch;
  }
  auto cur = clk;
  // WHEN a gate's enable is sampled: in the half-period just before the gate's
  // OWN active edge. An And gate (`c & en`) passes the rise of its clock operand
  // c, so its enable is sampled while c is low; the Or flavour (`c | ~en`) passes
  // c's fall, sampled while c is high. In ROOT time that edge is the root's rise
  // or fall depending on c's parity to the root: `~(en & ~clk)` is an And on
  // ~clk -- the same gate as `clk | ~en` -- and samples before the clk FALL.
  // Reading only the gate's flavour sampled it before the rise, half a period
  // early (a spurious BMC counterexample against the Or spelling of the same
  // netlist). Every gate of a chain must agree: an endpoint has one sample point.
  auto set_sample_point = [&](bool or_flavour, const hhds::Occurrence_pin& clock_operand) {
    const auto operand = resolve_chain(clock_operand, clocks, depth + 1);
    if (operand.refused) {
      ch.refused = true;
      ch.why = operand.why;
      return false;
    }
    const bool before_fall = or_flavour != operand.inverted;
    if (ch.gated && ch.guard_before_fall != before_fall) {
      ch.refused = true;
      ch.why
          = "is clocked through chained clock gates whose enables are sampled in different half-periods; the phase "
            "schedule models one guard sample point per state element";
      return false;
    }
    ch.guard_before_fall = before_fall;
    return true;
  };
  for (int hops = 0; hops < max_hops && !cur.is_invalid(); ++hops) {
    const auto cr = lc::control_root(cur, /*stop_at_clock_cell=*/true);
    ch.inverted = ch.inverted != cr.inverted;
    if (cr.net.is_invalid()) {
      return ch;
    }
    if (gu::is_graph_input_pin(cr.net) || cr.net.is_const()) {
      ch.root = cr.net;
      if (!cr.net.is_const() && gu::bits_of(cr.net) > 1) {
        // A bit of a clock BUS: key it the way encode.cpp's Clk_root does
        // (bare name for bit 0, `name[b]` otherwise), from the hop's own start
        // pin -- that is where the bit select sits.
        const auto cb = clock_input_bit(cur);
        if (cb && cb->first == gu::pin_name_of(cr.net)) {
          ch.root_bit = cb->second == 0 ? std::string{} : "[" + std::to_string(cb->second) + "]";
          ch.root_bit_index = cb->second;
        } else {
          ch.root_bit = "[?" + std::to_string(static_cast<uint64_t>(cur.get_class_index().value)) + "]";
        }
      }
      return ch;
    }
    auto n = cr.net.get_master_node();
    const auto op = gu::type_op_of(n);
    if (op == Ntype_op::Clock_cell) {
      if (const auto d = lc::sink_driver_hier(n, "div"); !d.is_invalid()) {
        if (!d.is_const() || !gu::const_of(d).is_just_i64()) {
          ch.refused = true;
          ch.why = "is clocked by a Clock_cell without a known constant divisor";
          return ch;
        }
        const auto div = gu::const_of(d).to_just_i64();
        if (div != 1) {
          ch.refused = true;
          ch.why = "is clocked by a Clock_cell with div=" + std::to_string(div) + ", which is not implemented (v1 is div=1 only)";
          return ch;
        }
      }
      const auto inv = lc::sink_driver_hier(n, "invert");
      if (!inv.is_invalid() && (!inv.is_const() || gu::const_of(inv).has_unknowns())) {
        ch.refused = true;
        ch.why = "is clocked by a Clock_cell without a known constant invert pin";
        return ch;
      }
      const bool invert = !inv.is_invalid() && !inv.is_known_false();
      const auto clk_ref = lc::sink_driver_hier(n, "clk_ref");
      for (const auto* name : {"en", "clock_gate_optional_enable"}) {
        const auto en = lc::sink_driver_hier(n, name);
        if (en.is_invalid() || en.is_known_true()) {
          continue;
        }
        if (!set_sample_point(invert, clk_ref)) {
          return ch;
        }
        ch.guards.push_back(en);
        ch.gated = true;
      }
      cur = clk_ref;
      continue;
    }
    if ((op == Ntype_op::And || op == Ntype_op::Or) && depth < 6) {
      // An INLINE clock gate, in either flavour:
      //   `clk & en`   -- ordinary ICG, enable latched while the clock is LOW
      //   `clk | ~en`  -- the active-low flavour, enable latched while it is HIGH
      // Both gate the SAME reference edges; only the enable's SAMPLE POINT
      // differs (see Icg_cone::invert). Recognizing only the And form left the
      // Or form's gated net as an internal "root", so a def holding one looked
      // like it had TWO unrelated clocks and was refused -- measured on minion's
      // prim_write_commit_rst_en (x6 parameterizations), which PROVES in 20ms
      // standalone and came back UNKNOWN in context.
      //
      // Exactly one operand may reach a clock; a constant operand is a WIDTH
      // MASK, not an enable (`x & 1` is how the slang reader spells a 1-bit
      // boolean control).
      hhds::Occurrence_pin clk_op;
      std::vector<hhds::Occurrence_pin> ens;
      int n_clock = 0;
      // Every DRIVER of every sink pin is one operand: a sink may carry more than
      // one (only a compact loop's carry-in does), and each of them counts toward
      // `n_clock` exactly as its edge used to -- so get_driver_pinS, plural; the
      // singular reader would keep only front() and undercount. Nothing runs
      // after the inner loop, so `continue` still means "on to the next operand".
      // inp_SORTED_pins, not the raw inp_pins(), is what makes the operand list
      // COMPLETE: hhds parks port 0 on the node itself, so the raw list omits it,
      // and port 0 is where the first operand of `clk & en` sits. Losing it drives
      // `n_clock` to 0 and the whole cone falls through ungated -- the exact
      // no-gating outcome the paragraph above says was measured.
      for (auto sink : n.inp_sorted_pins()) {
        for (auto driver : sink.get_driver_pins()) {
          if (driver.is_const()) {
            continue;
          }
          if (reaches_clock(driver, clocks, depth + 1)) {
            ++n_clock;
            clk_op = driver;
          } else {
            ens.push_back(driver);
          }
        }
      }
      // A held-latch operand is rewritten to the latch's transparent arm below,
      // which keeps no polarity: that is right for `clk & en_l` and for the
      // active-low flavour `clk | ~en_l` (both gate on en_l), but `clk & ~en_l`
      // / `clk | en_l` gate on the COMPLEMENT -- the guard is an occurrence pin
      // with no node to carry the inversion, and dropping it gated the clock on
      // the opposite enable (a design whose gate enable was inverted came back
      // PROVEN). Not a recognized gate: fail closed.
      // The same rewrite also assumes the latch is CLOSED at the gated edge --
      // transparent while the clock operand is low for `&`, high for `|`. A
      // latch open on the gated phase (`if (clk) en_l = en; clk & en_l`) passes
      // the enable straight through while the gated clock is high, so it is
      // not sampled before the edge at all; rewriting it to the arm proved such
      // a gate equivalent to the real one. Checked only when the latch's enable
      // provably reaches the same root as the clock operand (an activation
      // qualifier such as `!clk & __valid` keeps the old treatment).
      const bool inverted_latch_enable = std::any_of(ens.begin(), ens.end(), [&](const hhds::Occurrence_pin& en) {
        const auto er = lc::control_root(en, /*stop_at_clock_cell=*/true);
        if (er.net.is_invalid() || gu::is_graph_input_pin(er.net) || er.net.is_const() || gu::type_op_of(er.net.get_master_node()) != Ntype_op::Latch) {
          return false;
        }
        if (er.inverted != (op == Ntype_op::Or)) {
          return true;
        }
        const auto latch = er.net.get_master_node();
        const auto len = lc::sink_driver_hier(latch, "enable");
        if (len.is_invalid() || clk_op.is_invalid()) {
          return false;
        }
        const auto lr = lc::control_root(len, /*stop_at_clock_cell=*/true);
        const auto kr = lc::control_root(clk_op, /*stop_at_clock_cell=*/true);
        if (lr.net.is_invalid() || kr.net.is_invalid() || !(lr.net == kr.net)) {
          return false;
        }
        bool active_low = false;
        if (auto pc = lc::sink_driver_hier(latch, "posclk"); pc.is_const()) {
          active_low = gu::const_of(pc).is_known_false();
        }
        const bool open_while_low = (lr.inverted != active_low) != kr.inverted;
        return open_while_low != (op == Ntype_op::And);
      });
      if (n_clock == 1 && !ens.empty() && !inverted_latch_enable) {
        // `clk | ~en` is the active-low flavour: its enable is sampled before
        // its clock operand FALLS, an And gate's before it rises (in root time,
        // per that operand's parity; see set_sample_point).
        if (!set_sample_point(op == Ntype_op::Or, clk_op)) {
          return ch;
        }
        ch.live_guards.insert(ch.live_guards.end(), ens.begin(), ens.end());
        for (auto& en : ens) {
          // THE L1 ERROR. A real ICG latches its enable on the opposite phase
          // purely to suppress glitches: the latch closes exactly when the
          // consumer samples, so the consumer sees the value the latch was
          // passing THROUGH. Using the latch's held Q instead reads the PREVIOUS
          // period's enable -- a persistent full-cycle error, and invisible to a
          // symmetric check. `materialize_clock_cells` avoids it by cloning the
          // comb enable cone; an INLINED cell brings the latch itself, so undo
          // it here the same way `pass.single_edge` does.
          const auto er = lc::control_root(en, /*stop_at_clock_cell=*/true);
          if (er.net.is_invalid() || gu::is_graph_input_pin(er.net) || er.net.is_const()) {
            continue;
          }
          auto en_node = er.net.get_master_node();
          if (gu::type_op_of(en_node) != Ntype_op::Latch) {
            continue;
          }
          if (auto arm = lc::latch_transparent_arm(en_node); !arm.is_invalid()) {
            en = arm;
          }
        }
        ch.guards.insert(ch.guards.end(), ens.begin(), ens.end());
        ch.gated = true;
        cur = clk_op;
        continue;
      }
      ch.root = cr.net;  // a mask or an ambiguous cone: this node IS the root
      return ch;
    }
    ch.root = cr.net;  // some other derived clock: the caller decides what to do
    return ch;
  }
  if (!cur.is_invalid()) {
    ch.refused = true;
    ch.why = "is clocked through a clock chain beyond the phase scheduler's hop limit";
  }
  return ch;
}

// `!G & data_enable` is a qualified latch window, not another ICG.
// Resolving the And as a clock gate samples data_enable on the opposite edge
// and can manufacture a mixed-sample chain with G's real Clock_cell. Keep G's
// sampled clock guard and consume the one-bit data terms live at latch close.
std::optional<Clock_chain> qualified_window_chain(const hhds::Occurrence_pin& control, const lc::Design_clocks& clocks) {
  const bool trace = livehd::debug::env<"LHD_LEC_PHASE_PLAN">() != nullptr;
  auto reject = [&](const char* reason) -> std::optional<Clock_chain> {
    if (trace) {
      ::dprintf(STDERR_FILENO, "[LEC_WINDOW] qualified-window refused: %s\n", reason);
    }
    return std::nullopt;
  };
  const auto window = lc::control_root(control, true);
  if (window.net.is_invalid() || window.net.is_const() || gu::is_graph_input_pin(window.net) || window.inverted
      || gu::type_op_of(window.net.get_master_node()) != Ntype_op::And) {
    return reject("not a direct AND window");
  }
  hhds::Occurrence_pin clock;
  std::vector<hhds::Occurrence_pin> data;
  for (const auto& sink : window.net.get_master_node().inp_sorted_pins()) {
    for (const auto& driver : sink.get_driver_pins()) {
      if (driver.is_const()) {
        const auto value = gu::const_of(driver);
        if (value.is_just_i64() && (value.to_just_i64() & 1) != 0) {
          continue;  // every nonconstant operand is one bit
        }
        return reject("constant term masks off or leaves the window unknown");
      }
      if (reaches_clock(driver, clocks, 0)) {
        if (!clock.is_invalid()) {
          return reject("multiple clock operands");
        }
        clock = driver;
      } else {
        int width = gu::real_width(driver);
        if (width == 0 && gu::is_graph_input_pin(driver)) {
          width = gu::real_width(driver, *driver.get_graph()->get_io(), gu::pin_name_of(driver));
        }
        if (width != 1 || reaches_clock(driver, clocks, 0)) {
          return reject("qualifier not a declared one-bit data term");
        }
        data.push_back(driver);
      }
    }
  }
  if (clock.is_invalid() || data.empty()) {
    return reject("no clock or no data terms");
  }
  auto chain = resolve_chain(clock, clocks);
  if (chain.refused || !chain.gated || chain.guards.empty()) {
    return reject("clock factor not a modeled gate chain");
  }
  for (const auto& enable : chain.live_guards) {
    const auto held = lc::control_root(enable, true);
    if (held.net.is_invalid() || held.net.is_const() || gu::is_graph_input_pin(held.net) || held.inverted
        || gu::type_op_of(held.net.get_master_node()) != Ntype_op::Latch
        || !lc::gated_latch_closed_at(held.net.get_master_node(), chain.root, !chain.guard_before_fall)) {
      return reject("inline clock factor has no correctly phased held enable");
    }
  }
  chain.window_guards = std::move(data);
  return chain;
}

// Conditional transparency for a gated-low window observed only at the
// opposite, ungated edge. With G active, Q holds the value captured before the
// rise. With G inactive, the latch is still transparent, so those fall readers
// must see the current half-period's data instead. No other observation is
// admitted here: in particular, a primary output, another latch or a rising-edge
// reader needs a more general transparency model.
// A body-less `--lib` cell instance whose model is purely combinational: the
// preview reader walk crosses it like a native gate (any input may reach any
// output, which only over-approximates the readers it must check).
bool is_comb_lib_cell(const hhds::Occurrence_node& sub, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  if (sub_lib == nullptr) {
    return false;
  }
  auto it = sub_lib->find(sub.get_subnode_gid());
  return it != sub_lib->end() && it->second != nullptr && gu::is_pure_comb_body(it->second);
}

bool preview_off_forward(const hhds::Occurrence_node& latch, const Clock_chain& chain, const lc::Design_clocks& clocks, bool closes_on_rise,
                         const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib, absl::flat_hash_set<std::string>& reader_boxes) {
  if (!closes_on_rise || chain.guard_before_fall || chain.guards.empty() || !chain.window_guards.empty()) {
    return false;
  }
  const auto reset = lc::sink_driver_hier(latch, "reset_pin");
  if (!reset.is_invalid() && !reset.is_known_false()) {
    return false;
  }
  const auto window = lc::control_root(lc::sink_driver_hier(latch, "enable"), true);
  if (window.net.is_invalid() || window.net.is_const() || gu::is_graph_input_pin(window.net) || window.inverted == posclk_is_false(latch)) {
    return false;
  }
  const auto gate = window.net.get_master_node();
  if (gu::type_op_of(gate) == Ntype_op::Clock_cell) {
    const auto invert = lc::sink_driver_hier(gate, "invert");
    const auto div = lc::sink_driver_hier(gate, "div");
    if ((!invert.is_invalid() && !invert.is_known_false())
        || (!div.is_invalid() && (!div.is_const() || !gu::const_of(div).is_just_i64() || gu::const_of(div).to_just_i64() != 1))) {
      return false;
    }
  } else if (gu::type_op_of(gate) == Ntype_op::And && chain.live_guards.size() == 1) {
    // The native reader can retain an inline ICG. Its enable must actually be
    // held by a low-window latch; a live AND enable can glitch during high.
    const auto held = lc::control_root(chain.live_guards.front(), true);
    if (held.net.is_invalid() || held.net.is_const() || gu::is_graph_input_pin(held.net) || held.inverted
        || gu::type_op_of(held.net.get_master_node()) != Ntype_op::Latch || !lc::gated_latch_closed_at(held.net.get_master_node(), chain.root, true)) {
      return false;
    }
  } else {
    return false;
  }
  const auto latch_din = lc::sink_driver_hier(latch, "din");
  const auto open_data = lc::latch_transparent_arm(latch);
  std::vector<hhds::Occurrence_pin> work{latch.get_driver_pin(0)};
  absl::flat_hash_set<hhds::Occurrence_index> seen;
  bool saw_reader = false;
  const auto din_pid = Ntype::get_sink_pid(Ntype_op::Flop, "din");
  const auto en_pid = Ntype::get_sink_pid(Ntype_op::Flop, "enable");
  while (!work.empty()) {
    const auto from = work.back();
    work.pop_back();
    for (auto edge : from.out_edges()) {
      const auto sink = edge.sink.get_master_node();
      const auto op = gu::type_op_of(sink);
      // The frontend's explicit hold mux feeds Q back only to this latch's
      // own D. It is storage implementation, not an external observation.
      if (op == Ntype_op::Latch && sink.get_occurrence_index() == latch.get_occurrence_index()
          && edge.sink.get_port_id() == Ntype::get_sink_pid(Ntype_op::Latch, "din") && from == latch_din && !open_data.is_invalid() && open_data != latch_din) {
        continue;
      }
      if (op == Ntype_op::Flop) {
        if (edge.sink.get_port_id() != din_pid && edge.sink.get_port_id() != en_pid) {
          return false;
        }
        const auto pc = lc::sink_driver_hier(sink, "posclk");
        if (!pc.is_invalid() && !pc.is_const()) {
          return false;
        }
        const auto reader = resolve_chain(lc::sink_driver_hier(sink, "clock_pin"), clocks);
        const bool rising = !posclk_is_false(sink) != reader.inverted;
        if (reader.refused || reader.gated || reader.root.is_invalid() || reader.root != chain.root || reader.root_bit != chain.root_bit || rising) {
          return false;
        }
        saw_reader = true;
        continue;
      }
      const bool comb_cell = op == Ntype_op::Sub && is_comb_lib_cell(sink, sub_lib);
      if (op == Ntype_op::Sub && !comb_cell) {
        if (const auto sio = sink.get_subnode_io(); sio != nullptr) {
          reader_boxes.insert(std::string(sio->get_name()));
        }
        return false;
      }
      if (gu::is_graph_output_pin(edge.sink) || op == Ntype_op::Clock_cell || (!comb_cell && !Ntype::is_comb(op))) {
        return false;
      }
      if (!seen.insert(sink.get_occurrence_index()).second) {
        continue;
      }
      if (seen.size() > 4096) {
        return false;
      }
      for (auto out : sink.out_sorted_pins()) {
        work.push_back(out);
      }
    }
  }
  return saw_reader;
}

// One canonical name per root net. The CLOCK FOREST is consulted first: it maps
// a def's clock PORT (and its implicit clock, port "") to the root the design's
// instance bindings prove it carries, so `clk_i` in one def and `clock` in
// another are one root rather than two. Without it — an unmapped def, or no
// forest at all — the port's own name stands, which is the pre-propagation
// behaviour. An internal root falls back to a per-graph id; a design whose clock
// is internal logic is refused anyway.
//
// `owner` is the def the ENDPOINT lives in, needed for the implicit clock: a
// `reg x = 0` has no cone at all, so the only thing that identifies its clock is
// which module it is in.
//
// `bit` is Clock_chain::root_bit: a multi-bit input's bits are DISTINCT roots
// (`clks` for bit 0, `clks[1]`, ...), the same identity encode.cpp's Clk_root
// gives them, so a design clocked from two bits of one bus is multi-root here
// and keeps the encoder's bit-aware detected-edge path.
std::string root_key(const hhds::Occurrence_pin& root, const hhds::Occurrence_node* owner, const Clock_forest* forest, std::string_view bit = {}) {
  if (root.is_invalid()) {
    if (forest != nullptr && owner != nullptr) {
      if (auto* r = forest->find(owner->get_graph()->get_name(), "")) {
        return *r;  // the module's own clock, resolved top-down
      }
    }
    return "\x01implicit";
  }
  if (gu::is_graph_input_pin(root)) {
    std::string nm{gu::pin_name_of(root)};
    if (forest != nullptr) {
      if (auto* r = forest->find(root.get_graph()->get_name(), nm)) {
        // A forest root may already name a bus bit (`clks[1]`, a 1-bit port
        // bound to that bit); the forest maps a MULTI-bit port only to a whole
        // input, so `bit` (non-empty only on a multi-bit port) never stacks on
        // a bit. Should it ever, the composed key is not that bit: fall back
        // to the port's own name, as an unmapped port does.
        if (bit.empty() || r->empty() || r->back() != ']') {
          return *r + std::string{bit};
        }
        return nm + std::string{bit};
      }
    }
    return nm + std::string{bit};
  }
  return "\x02" + std::to_string(static_cast<uint64_t>(root.get_class_index().value));
}

}  // namespace

std::string Phase_plan::signature() const {
  return "phase4:" + root_clock + ":" + std::to_string(n_flop_rise) + "/" + std::to_string(n_flop_fall) + "/" + std::to_string(n_latch_low) + "/"
         + std::to_string(n_latch_high) + "/" + std::to_string(n_latch_data) + "/" + std::to_string(n_mem_rise) + "/" + std::to_string(n_mem_fall) + "/"
         + std::to_string(n_guards) + "/" + std::to_string(n_latch_off_read) + "/" + std::to_string(n_latch_window_guards);
}

std::string Phase_plan::describe() const {
  std::string s = "root=" + (root_clock.empty() ? std::string("<implicit>") : root_clock);
  s += ", flops rise/fall=" + std::to_string(n_flop_rise) + "/" + std::to_string(n_flop_fall);
  s += ", clock latches low/high=" + std::to_string(n_latch_low) + "/" + std::to_string(n_latch_high);
  s += ", gated-off fall forwards=" + std::to_string(n_latch_off_read);
  s += ", live latch-window qualifiers=" + std::to_string(n_latch_window_guards);
  s += ", data latches=" + std::to_string(n_latch_data);
  s += ", transparent latches=" + std::to_string(n_latch_transparent);
  s += ", mem rise/fall=" + std::to_string(n_mem_rise) + "/" + std::to_string(n_mem_fall);
  s += ", sampled clock guards=" + std::to_string(n_guards);
  return s;
}

Phase_plan plan_phases(hhds::Graph* g, const absl::flat_hash_map<std::string, bool>* collapse_defs, const Clock_forest* clock_forest,
                       const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  Phase_plan plan;
  if (g == nullptr) {
    return plan;
  }
  // Match the encoder's ambient opacity EXACTLY (encode.cpp builds the same set
  // the same way, from a hierarchical fast_hier scan so a collapse def reached
  // only below a flattened parent is still found).
  // FAST REJECT. plan_phases materializes the flattened instance tree
  // (forward_hier), and prove_equal is re-entered per def, per engine and on
  // every tier-2 retry -- so on a large hierarchy that walk is the analysis's
  // whole cost, paid over and over for designs that have nothing to schedule.
  // fast_hier is O(depth) and needs no topological order: if the tree holds no
  // Latch, no negedge state and no Clock_cell anywhere, there is nothing this
  // analysis could say. It deliberately IGNORES the opaque scope (fast_hier
  // cannot honor one), which only ever makes it fall through to the full walk.
  {
    bool interesting = false;
    for (auto n : g->grouped_hierarchy().nodes()) {
      const auto op = gu::type_op_of(n);
      if (op == Ntype_op::Latch || op == Ntype_op::Clock_cell) {
        interesting = true;
        break;
      }
      if ((op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Memory) && posclk_is_false(n)) {
        interesting = true;
        break;
      }
      // A posedge register on an INVERTED clock commits at the fall just like a
      // negedge one (a mapped `DFF(.CLK(INV(CP)))` is the sampling flop
      // of a flop-based clock gate cell). Edge normalization rewrites that into a negedge flop only when
      // it applies; when it declines (a negedge flop inside a retained def on
      // the other side), rejecting here scheduled the flop at the rise.
      if (op == Ntype_op::Flop || op == Ntype_op::Fflop) {
        const auto ck = lc::sink_driver_hier(n, "clock_pin");
        if (!ck.is_invalid() && !ck.is_const() && lc::control_root(ck, /*stop_at_clock_cell=*/true).inverted) {
          interesting = true;
          break;
        }
      }
    }
    if (!interesting) {
      if (livehd::debug::env<"LHD_LEC_PHASE_PLAN">() != nullptr) {
        ::dprintf(STDERR_FILENO, "[LEC_PLAN] %-46s FAST-REJECT (no latch / negedge / Clock_cell anywhere)\n", std::string{g->get_name()}.c_str());
      }
      return plan;  // ok, !multi, !needs_plan -- the legacy encoding is exact
    }
  }
  ankerl::unordered_dense::set<hhds::Gid> opaque_subs;
  if (collapse_defs != nullptr) {
    for (auto sn : g->grouped_hierarchy().nodes()) {
      if (gu::type_op_of(sn) != Ntype_op::Sub) {
        continue;
      }
      auto sio = sn.get_subnode_io();
      if (sio != nullptr && collapse_defs->count(std::string(sio->get_name())) > 0) {
        opaque_subs.insert(sn.get_subnode_gid());
      }
    }
  }
  const ankerl::unordered_dense::set<hhds::Gid>* opaque = opaque_subs.empty() ? nullptr : &opaque_subs;
  lc::Design_clocks clocks(g, /*hier=*/true, opaque);

  absl::flat_hash_set<std::string> roots;       // distinct root nets any endpoint commits on
  absl::flat_hash_set<std::string> guard_keys;  // distinct sampled guards
  bool implicit_root = false;
  std::string implicit_root_key = "\x01implicit";
  std::string derived_root;  // an endpoint whose clock is not a clock INPUT
  // A multi-bit clock input's root key -> the ONE bit it stands for (decided
  // bits only), and an endpoint whose bus bit the walk could NOT decide.
  absl::flat_hash_map<std::string, int> bus_root_bit;
  std::string bus_undecided;
  auto note_bus_root = [&](const Clock_chain& c, const std::string& key, const std::string& who) {
    if (!gu::is_graph_input_pin(c.root) || gu::bits_of(c.root) <= 1) {
      return;
    }
    if (c.root_bit_index >= 0) {
      bus_root_bit[key] = c.root_bit_index;
    } else if (bus_undecided.empty()) {
      bus_undecided = who;
    }
  };

  auto refuse = [&](const std::string& msg) {
    if (plan.ok) {
      plan.ok = false;
      plan.error = msg;
    }
  };

  for (auto node : g->occurrences(opaque).nodes(hhds::Node_order::forward)) {
    const auto op = gu::type_op_of(node);
    if (op != Ntype_op::Flop && op != Ntype_op::Fflop && op != Ntype_op::Latch && op != Ntype_op::Memory) {
      continue;
    }
    // Match the encoder's state cuts. A mapped lane may have no Q readers
    // but still participate in a packed next-state comparison. Omitting its
    // clock guard here makes it appear to write on every rising edge.
    if (op == Ntype_op::Flop || op == Ntype_op::Latch) {
      if (node.get_driver_pin(0).is_invalid()) {
        continue;
      }
    } else if (!node.has_out_edges()) {
      continue;
    }
    Phase_endpoint e;
    const bool is_latch = op == Ntype_op::Latch;
    // A latch's window is controlled by its ENABLE (its gate IS its enable);
    // everything else by `clock_pin`.
    auto ctrl = lc::sink_driver_hier(node, is_latch ? "enable" : "clock_pin");
    if (op == Ntype_op::Memory) {
      const auto type = lc::sink_driver_hier(node, "type");
      if (type.is_const() && gu::const_of(type).is_just_i64() && gu::const_of(type).to_just_i64() == Ntype::Memory_type_array) {
        continue;  // a combinational array has no commit clock
      }
      if (ctrl.is_invalid()) {
        // Port zero can be an asynchronous read. The memory's base clock is
        // the first driven clock sink, just as in the encoder and cgen; an
        // absent port-zero clock does not introduce an implicit clock beside
        // the real write clocks. Other ports still join the root census below.
        constexpr auto stride = static_cast<int>(Ntype::Memory_port_stride);
        const auto ck_pid = static_cast<int>(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin"));
        for (const auto& sink : node.inp_sorted_pins()) {
          if (static_cast<int>(sink.get_port_id()) % stride != ck_pid) {
            continue;
          }
          for (const auto& driver : sink.get_driver_pins()) {
            if (!driver.is_invalid()) {
              ctrl = driver;
              break;
            }
          }
          if (!ctrl.is_invalid()) {
            break;
          }
        }
      }
    }
    // An ALWAYS-OPEN latch (no enable pin -- tolg wires none when every path
    // writes the reg -- or a constant-true one) stores nothing. Classify it
    // BEFORE any clock question is asked: it has no window, so it has no closing
    // edge and no phase, and resolving its constant control cone would land on a
    // "derived clock" and refuse what is really a combinational buffer.
    if (is_latch && (ctrl.is_invalid() || (ctrl.is_const() && !ctrl.is_known_false()))) {
      e.transparent = true;
      e.phase = Phase::Rise;
      ++plan.n_latch_transparent;
      plan.ep[box_node_key(node)] = std::move(e);
      continue;
    }
    Clock_chain ch = resolve_chain(ctrl, clocks);
    if (is_latch && (ch.gated || ch.refused)) {
      if (auto qualified = qualified_window_chain(ctrl, clocks)) {
        ch = std::move(*qualified);
      }
    }
    if (ch.refused) {
      refuse("state element `" + gu::debug_name(node) + "` " + ch.why);
      continue;
    }
    const bool implicit = ctrl.is_invalid() || ch.root.is_invalid();
    if (implicit && !is_latch) {
      // `reg x = 0`: the module's own clock -- a real commit class, not an
      // unresolvable cone. The forest names it (top-down, from whichever root
      // reaches this module); without one it stays the synthetic "\x01implicit".
      implicit_root_key = root_key({}, &node, clock_forest);
      implicit_root = true;
    }

    bool clock_role = true;
    if (is_latch) {
      // Clock-role vs data-role is the whole classification. Only a latch whose
      // window is controlled by the root CLOCK gets close-before-edge
      // scheduling; a data-gated latch can close in any microstep.
      clock_role = !implicit && (clocks.is_clock(ch.root) || ch.gated);
    }

    // `rising` = the edge of the ROOT net this endpoint commits on.
    //   flop  : posclk (negedge => fall), flipped by every cone inversion
    //   latch : transparent while the gate is asserted, so it COMMITS when the
    //           gate deasserts -- an active-HIGH window closes on the FALL.
    bool rising = is_latch ? ch.inverted : (!posclk_is_false(node) != ch.inverted);
    if (is_latch && posclk_is_false(node)) {
      rising = !rising;  // active-LOW enable polarity flips the closing edge
    }

    if (op == Ntype_op::Memory) {
      e.phase = rising ? Phase::Rise : Phase::Fall;
      (rising ? plan.n_mem_rise : plan.n_mem_fall) += 1;
    } else if (is_latch && clock_role) {
      // A GATED window is encoded below as "commit at the closing edge iff the
      // gate's enable held", i.e. a gated-OFF clock HOLDS the latch. That is
      // only true when the gated-off clock keeps the window SHUT. A window
      // open while the gated clock is LOW (`if (!(clk & en_l)) p = d`, minion's
      // register-file preview latch) is transparent for the whole period when
      // gated off -- modelling it as a hold refuted the latch against its own
      // flattening and proved it equal to a latch that really holds. The same
      // holds for a window with an OR-ed data term (`rst | (clk & en_1p)`,
      // minion's write-commit latch): the Or hop was read as the active-low
      // gate flavour and the window encoded as "commit iff rst & en_1p",
      // which proved a twin whose reset only fires under en_1p. A hold-only
      // close cannot model a window open in both phases. Only the qualified
      // opposite-edge preview below forwards settled data while gated off.
      // (A latch whose every reader is masked by that same gated clock -- an
      // ICG's own enable latch on a gated clock -- is unobservable while gated
      // off, so the hold model stays exact for it.)
      if (ch.gated && !lc::gated_latch_closed_at(node, ch.root, /*closed_level=*/rising)
          && !lc::gated_latch_masked_off(node, [&](const hhds::Occurrence_node& cell) { return is_comb_lib_cell(cell, sub_lib); })) {
        if (preview_off_forward(node, ch, clocks, rising, sub_lib, plan.reader_boxes)) {
          e.forward_off_at_fall = true;
          ++plan.n_latch_off_read;
        } else {
          refuse("latch `" + gu::debug_name(node)
                 + "` has a gated clock window that is not closed for a whole clock phase (it can stay transparent "
                   "through the phase it would hold in: gated off, or opened by an OR-ed term); the phase schedule "
                   "cannot model it");
          continue;
        }
      }
      // Transparent-LOW closes at the RISE, so it must commit in the microstep
      // IMMEDIATELY BEFORE the rise batch; transparent-HIGH closes at the FALL.
      e.phase = rising ? Phase::Close_low : Phase::Close_high;
      e.clock_role_latch = true;
      (rising ? plan.n_latch_low : plan.n_latch_high) += 1;
    } else if (is_latch) {
      e.phase = Phase::Rise;
      e.data_latch = true;
      ++plan.n_latch_data;
    } else {
      e.phase = rising ? Phase::Rise : Phase::Fall;
      (rising ? plan.n_flop_rise : plan.n_flop_fall) += 1;
    }

    // A recognized gate contributes a guard sampled on the INACTIVE PHASE
    // IMMEDIATELY BEFORE THE CELL'S OWN ACTIVE EDGE -- parity of the CELL, not
    // of the consumer. Pinning it to the rise unconditionally reads an inverted
    // cell's guard half a period early, which is a wrong verdict rather than an
    // UNKNOWN (`phase_clock_gate_invert` is exactly that fixture).
    if (ch.gated && !ch.guards.empty()) {
      e.guard_sample = ch.guard_before_fall ? Phase::Close_high : Phase::Close_low;
      // A window that is the gate's complement (`!(clk & en_l)`) closes in the
      // microstep in which en_l itself closes: en_l's Q is then still the value
      // of the period before, so read what en_l passes through (`guards`).
      e.live_guard = is_latch && clock_role && e.phase != e.guard_sample && !e.forward_off_at_fall && ch.window_guards.empty()
                     && !ch.live_guards.empty();
      const auto& guards = e.live_guard ? ch.live_guards : ch.guards;
      std::string digest = root_key(ch.root, &node, clock_forest, ch.root_bit) + (ch.guard_before_fall ? "-" : "+");
      for (const auto& gp : guards) {
        digest += "&" + cone_identity(gp);
      }
      e.guard_key = "\x01" + std::string(e.live_guard ? "latchguard:" : "ckguard:") + digest;
      if (!e.live_guard && guard_keys.insert(e.guard_key).second) {
        (ch.guard_before_fall ? plan.n_guard_high : plan.n_guard_low) += 1;
      }
      plan.guard_cones[e.guard_key] = guards;
    }

    if (!ch.window_guards.empty()) {
      std::string digest = root_key(ch.root, &node, clock_forest, ch.root_bit);
      for (const auto& cone : ch.window_guards) {
        digest += "&" + cone_identity(cone);
      }
      e.window_guard_key = "\x01windowguard:" + digest;
      plan.guard_cones[e.window_guard_key] = ch.window_guards;
      ++plan.n_latch_window_guards;
    }

    // Only a CLOCK-role endpoint contributes a clock root. A DATA-gated latch
    // commits on its ENABLE, which is ordinary logic -- counting that net as a
    // "clock root" made every def holding one look multi-clock and refused it by
    // name (measured on minion's prim_write_commit_rst_en x6, which holds one
    // clock-role and one data-role latch and PROVES standalone in 20ms).
    const bool clock_root_endpoint = !is_latch || clock_role;
    if (!implicit && clock_root_endpoint) {
      const auto rk = root_key(ch.root, &node, clock_forest, ch.root_bit);
      roots.insert(rk);
      note_bus_root(ch, rk, gu::debug_name(node));
      // v1 orders ONE ROOT CLOCK, and a root is a clock INPUT. Anything else --
      // a mux-selected clock, a divider built from logic, an unrecognized gate
      // whose cell materialization did not fire -- has no defined edge sequence
      // to schedule against, and scheduling it anyway would silently declare a
      // gated clock equal to an ungated one. Named refusal (only when the
      // schedule is actually required; a plain posedge design keeps the
      // encoder's existing detected-edge path either way).
      if (!gu::is_graph_input_pin(ch.root)) {
        derived_root = gu::debug_name(node);
      }
    }
    // A Memory with PER-PORT clocks: `clock_pin` above is only sink 0 (port 0 /
    // the whole array). Port `p` is clocked by sink `p*Memory_port_stride +
    // clock_pin` -- the rule encode.cpp's memory_clocks applies -- and every one
    // of those lanes is a commit class too. Reading sink 0 alone made a memory
    // with port 0 on Clock_cell(clk_a,en) and port 1 on clk_b look single-root:
    // the plan then owned the memory and committed EVERY port on clk_a's
    // schedule with port 0's guard, so moving the clk_b write to clk_a, or
    // gating it with `&& en`, was PROVEN (equiv/lec/mem_clock_cell_planroot*).
    // Each lane's root joins `roots`; two roots make the plan multi-root, and
    // the encoder's per-port detected-edge path (each sink with its own
    // Clock_cell gate) commits the memory instead. A lane's GATE is not a plan
    // guard: the endpoint carries ONE guard (sink 0's), and the encoder refuses a
    // phase-scheduled port behind a different Clock_cell than port 0.
    if (op == Ntype_op::Memory) {
      constexpr auto stride = static_cast<int>(Ntype::Memory_port_stride);
      const auto ck_pid = static_cast<int>(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin"));
      for (const auto& sink : node.inp_sorted_pins()) {
        const auto raw = static_cast<int>(sink.get_port_id());
        if (raw == ck_pid || raw % stride != ck_pid) {
          continue;
        }
        for (const auto& lane_drv : sink.get_driver_pins()) {
          if (lane_drv.is_invalid() || lane_drv.is_const()) {
            continue;  // a tied-off (idle) port clock never ticks
          }
          Clock_chain lch = resolve_chain(lane_drv, clocks);
          if (lch.refused) {
            refuse("memory `" + gu::debug_name(node) + "` port " + std::to_string(raw / stride) + " clock " + lch.why);
            continue;
          }
          if (lch.root.is_invalid()) {
            implicit_root_key = root_key({}, &node, clock_forest);
            implicit_root = true;
            continue;
          }
          // One phase per memory endpoint: a lane on the opposite edge of the
          // same root has no microstep here (the encoder refuses mixed-edge
          // memories too, so this is belt and braces for a plan that IS used).
          if (lch.inverted != ch.inverted) {
            refuse("memory `" + gu::debug_name(node) + "` port " + std::to_string(raw / stride)
                   + " commits on the opposite clock edge to port 0; the phase schedule models one phase per memory");
          }
          const auto lrk = root_key(lch.root, &node, clock_forest, lch.root_bit);
          roots.insert(lrk);
          note_bus_root(lch, lrk, gu::debug_name(node));
          if (!gu::is_graph_input_pin(lch.root)) {
            derived_root = gu::debug_name(node);
          }
        }
      }
    }
    if (op == Ntype_op::Fflop && e.phase != Phase::Rise) {
      refuse("fluid flop `" + gu::debug_name(node) + "` is not on the rise batch; fluid timing is not scheduled");
    }
    plan.ep[box_node_key(node)] = std::move(e);
  }

  plan.n_guards = static_cast<int>(guard_keys.size());
  if (implicit_root) {
    roots.insert(implicit_root_key);
  }
  plan.n_roots = static_cast<int>(roots.size());
  // WHEN FOUR MICROSTEPS ARE REQUIRED: some endpoint does not commit at the root
  // RISE. That is a CLOCK-ROLE latch (it closes half a period away from the edge
  // batch that reads it) or a negedge flop / memory port.
  //
  // Deliberately NOT triggered by: a DATA-gated latch (ordinary tick semantics,
  // it joins the rise batch and is exactly a flop-with-enable at P=1), an
  // always-transparent latch (a wire), or a recognized clock GATE (M9 already
  // encodes a Clock_cell exactly at P=1 -- "commit iff the enable held at this
  // edge"). Those need the PLAN, not the microsteps; see needs_plan(). Promoting
  // them to four encodes per period would quadruple the cost of the whole minion
  // corpus for no verdict it does not already get -- and it measurably COSTS
  // verdicts, because the single-step inductive engine declines a multi design
  // and the bounded-BMC fallback is suppressed under a speculative state pair.
  plan.multi = plan.n_flop_fall > 0 || plan.n_latch_low > 0 || plan.n_latch_high > 0 || plan.n_mem_fall > 0;
  if (!roots.empty()) {
    std::vector<std::string> sorted(roots.begin(), roots.end());
    std::sort(sorted.begin(), sorted.end());
    plan.root_clock = sorted.front() == "\x01implicit" ? "" : sorted.front();
    if (sorted.size() == 1) {
      if (auto it = bus_root_bit.find(sorted.front()); it != bus_root_bit.end()) {
        plan.root_bus_bit = it->second;
      }
    }
    if (sorted.size() > 1 && plan.multi) {
      // v1 imposes a TOTAL ORDER for ONE root clock. Two unrelated roots have no
      // order to impose, and inventing one is a wrong verdict, so fail closed
      // naming them. (A flop-only design with unrelated roots never gets here:
      // `multi` stays false and the legacy detected-edge encoding still runs.)
      std::string names;
      for (const auto& r : sorted) {
        names += (names.empty() ? "" : ", ") + (r == "\x01implicit" ? std::string("<implicit>") : r);
      }
      refuse("the phase schedule needs a total order between " + std::to_string(sorted.size()) + " unrelated clock roots {" + names
             + "}; v1 orders ONE root clock");
    }
  }
  if (plan.multi && !derived_root.empty()) {
    refuse("state element `" + derived_root
           + "` has a derived clock the phase schedule cannot model (not a clock input, and not a recognized "
             "Clock_cell / `<clock> & <enables>` gate)");
  }
  // The ROOTS above are bit-aware (Clock_chain::root_bit, the identity
  // encode.cpp's Clk_root gives a clock): `clks` for bit 0, `clks[1]`, ... So two
  // bits of one bus are two roots -- multi-root, which keeps the encoder's
  // bit-aware detected-edge path for flops and memories, or a by-name refusal
  // when microsteps are needed -- and ONE bit used alone is one root that
  // schedules like any scalar clock (the schedule never reads the root's value
  // to commit an endpoint; the one place it does, a Clock_cell read as data,
  // checks `root_bus_bit`). Whether the two SIDES schedule on the same root is
  // the caller's cross-side check (query.cpp), as it is for scalar clocks.
  //
  // What stays refused is a bus bit the walk could NOT decide: its "[?id]" key
  // is unique per cone, so as the ONLY root it would let a plan that owns the
  // flops commit them on an unknown bit, which no cross-side check can compare.
  if (!bus_undecided.empty() && plan.n_roots <= 1 && plan.needs_plan()) {
    refuse("state element `" + bus_undecided
           + "` is clocked by a bit of a multi-bit input that the clock walk cannot identify; the phase schedule "
             "cannot tell which bit of the bus it commits on");
  }
  // LHD_LEC_PHASE_LOG-style diagnostic, emitted LAST: `multi`, `n_roots` and the
  // refusals are all decided above, and printing before they are set reports a
  // plan that does not exist (it cost an hour of chasing a phantom `multi=0`).
  if (livehd::debug::env<"LHD_LEC_PHASE_PLAN">() != nullptr) {
    // An isolated prover can inherit stderr's FILE lock from another thread at fork. Write to the descriptor directly.
    ::dprintf(STDERR_FILENO, "[LEC_PLAN] %-46s %s roots=%d multi=%d needs_plan=%d multi_root=%d ok=%d %s\n", std::string{g->get_name()}.c_str(),
              plan.describe().c_str(), plan.n_roots, plan.multi ? 1 : 0, plan.needs_plan() ? 1 : 0, plan.multi_root() ? 1 : 0, plan.ok ? 1 : 0,
              plan.error.c_str());
  }
  return plan;
}

const Clock_context::Info& Clock_context::info_of(hhds::Graph* g) {
  auto [entry, fresh] = infos.try_emplace(g->get_gid());
  Info& info = entry->second;
  if (!fresh) {
    return info;
  }
  absl::flat_hash_set<std::string> ports;
  std::vector<hhds::Pin_class> work;
  // A clock wired straight from an input port keeps its edge; one that crosses
  // any cell may be inverted, gated or divided, so it counts as scheduled.
  const auto clocked_by = [&](const hhds::Pin_class& driver) {
    if (driver.is_invalid() || driver.is_const() || !gu::is_graph_input_pin(driver)) {
      info.implicit = true;
    }
    if (driver.is_invalid() || driver.is_const()) {
      return;
    }
    info.scheduled = info.scheduled || !gu::is_graph_input_pin(driver);
    work.push_back(driver);
  };
  for (auto node : g->body().nodes()) {
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Clock_cell || op == Ntype_op::Latch) {
      info.scheduled = true;
    }
    if (op == Ntype_op::Latch) {
      clocked_by(gu::get_driver_of_sink_name(node, "enable"));
    } else if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Memory) {
      const auto posclk = gu::get_driver_of_sink_name(node, "posclk");
      info.scheduled = info.scheduled || posclk.is_known_false();
      if (op != Ntype_op::Memory) {
        clocked_by(gu::get_driver_of_sink_name(node, "clock_pin"));
        continue;
      }
      constexpr auto stride = static_cast<int>(Ntype::Memory_port_stride);
      const auto clock_pid = static_cast<int>(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin"));
      bool driven = false;
      for (const auto& sink : node.inp_sorted_pins()) {
        if (static_cast<int>(sink.get_port_id()) % stride == clock_pid) {
          for (const auto& driver : sink.get_driver_pins()) {
            driven = true;
            clocked_by(driver);
          }
        }
      }
      info.implicit = info.implicit || !driven;
    } else if (op == Ntype_op::Sub) {
      auto* child = resolve ? resolve(node.get_subnode_gid()) : nullptr;
      if (child == nullptr) {
        child = node.get_subnode_graph().get();  // the library that owns the instance keeps the body alive
      }
      if (child == nullptr) {
        continue;
      }
      if (std::find(info.below.begin(), info.below.end(), child) == info.below.end()) {
        info.below.push_back(child);
      }
      const auto& inside = info_of(child);
      info.scheduled = info.scheduled || inside.scheduled;
      const auto io = node.get_subnode_io();
      for (const auto& port : inside.ports) {
        if (!io->has_input(port)) {
          continue;
        }
        const auto pid = io->get_input_port_id(port);
        for (const auto& sink : node.inp_sorted_pins()) {
          if (sink.get_port_id() == pid) {
            for (const auto& driver : sink.get_driver_pins()) {
              clocked_by(driver);
            }
          }
        }
      }
    }
  }
  absl::flat_hash_set<hhds::Class_index> seen;
  while (!work.empty()) {
    const auto pin = work.back();
    work.pop_back();
    if (gu::is_graph_input_pin(pin)) {
      ports.insert(std::string{gu::pin_name_of(pin)});
      continue;
    }
    const auto node = pin.get_master_node();
    const auto op = gu::type_op_of(node);
    if (op == Ntype_op::Flop || op == Ntype_op::Fflop || op == Ntype_op::Latch || op == Ntype_op::Memory || !seen.insert(node.get_class_index()).second) {
      continue;  // a register output is a net of this definition, never a port
    }
    if (op == Ntype_op::Clock_cell) {  // its enable gates the edge and is never the root
      if (const auto clock = gu::get_driver_of_sink_name(node, "clk_ref"); !clock.is_invalid() && !clock.is_const()) {
        work.push_back(clock);
      }
      continue;
    }
    for (const auto& sink : node.inp_sorted_pins()) {
      for (const auto& driver : sink.get_driver_pins()) {
        if (!driver.is_invalid() && !driver.is_const()) {
          work.push_back(driver);
        }
      }
    }
  }
  info.ports.assign(ports.begin(), ports.end());
  std::sort(info.ports.begin(), info.ports.end());
  std::sort(info.below.begin(), info.below.end(), [](const hhds::Graph* a, const hhds::Graph* b) { return a->get_name() < b->get_name(); });
  return info;
}

std::string Clock_context::key(hhds::Graph* g, const Clock_forest& forest) {
  if (const auto known = keys.find(g->get_gid()); known != keys.end()) {
    return known->second;
  }
  const auto& info = info_of(g);
  std::string text;
  const auto row = [&](std::string_view port) {
    const auto* root = forest.find(g->get_name(), port);
    text += std::format("{}\x1f", port);
    if (root != nullptr) {
      // A root may name one bit of a clock bus; both tops declare the bus.
      const auto bus = root->ends_with(']') ? root->substr(0, root->rfind('[')) : *root;
      text += std::format("{}\x1f{}", *root, forest.top_inputs_both.contains(bus) ? 1 : 0);
    }
    text += '\n';
  };
  for (const auto& port : info.ports) {
    row(port);
  }
  if (info.implicit) {
    row("");
  }
  for (auto* child : info.below) {
    text += std::format("{}\x1e{}\n", child->get_name(), key(child, forest));
  }
  const auto low = hash_util::fnv1a64(text);
  return keys.emplace(g->get_gid(), std::format("{:016x}{:016x}", low, hash_util::mix64(hash_util::fnv1a64(text, ~low)))).first->second;
}

std::vector<hhds::Node_class> data_gated_latches(hhds::Graph* top, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>* sub_lib) {
  std::vector<hhds::Node_class> out;
  const auto plan = plan_phases(top, nullptr, nullptr, sub_lib);
  if (plan.n_latch_data == 0) {
    return out;
  }
  absl::flat_hash_map<std::pair<hhds::Graph*, hhds::Class_index>, bool> data_everywhere;
  std::vector<hhds::Node_class> order;
  for (auto node : top->occurrences().nodes(hhds::Node_order::forward)) {
    if (gu::type_op_of(node) != Ntype_op::Latch) {
      continue;
    }
    const auto it = plan.ep.find(box_node_key(node));
    const bool data = it != plan.ep.end() && it->second.data_latch;
    const auto base = node.base_node();
    const auto [known, first] = data_everywhere.try_emplace({base.get_graph(), base.get_class_index()}, data);
    if (first) {
      order.push_back(base);
    } else {
      known->second = known->second && data;
    }
  }
  std::copy_if(order.begin(), order.end(), std::back_inserter(out),
               [&](const hhds::Node_class& n) { return data_everywhere.at({n.get_graph(), n.get_class_index()}); });
  return out;
}

}  // namespace livehd::lec
