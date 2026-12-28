// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <string>
#include <vector>

#include "hhds/graph.hpp"
#include "pass.hpp"

// EDGE NORMALIZATION.
//
// One LGraph->LGraph transformation that REMOVES latches and negedge state, so
// the cvc5 encoder (and anything else that assumes "one step = one commit")
// never has to model sub-cycle time. It is the plan of record for the two holes
// M4 left: the encoder refuses a `Latch` outright, and it cannot tell a negedge
// flop from a posedge one on the same clock.
//
// CONDITIONAL BY DESIGN. The pass does not run at all unless the design has a
// latch, a negedge flop, or more than one clock net (livehd::latch_contract::
// needs_single_edge). A plain posedge single-clock design never enters this
// code path, is never re-emitted, and therefore cannot change a verdict — that
// is the whole blast-radius argument, and it is why this can land without
// re-baselining the corpus.
//
// SCOPE: VERIFICATION AND SIMULATION ONLY, never on
// the synthesis path — slot enables and a phase divider cost QoR, and the
// netlist handed to ABC must still contain a real `always_latch`. But it must
// stand as a genuinely semantics-preserving transformation, not a formal-only
// hack: same bar as any other pass.
//
// WHAT IT DOES. Every state element becomes a plain `Flop` on a single posedge
// clock. When the design's commit classes all land at the same instant the
// transformation is just a retype (P = 1, no divider, no solver change). When
// they do not, the original timing is carried by a synthesized phase divider
// plus per-flop slot enables, so an INTRA-step ordering problem (a negedge flop
// reads a posedge Q committed earlier in the SAME step) becomes an ordinary
// CROSS-step one the existing Flop encoding already handles.
//
// FAIL CLOSED. A partial lowering reproduces the exact step-1 counterexample
// M4 died on, with no diagnostic anywhere. So anything not understood — a
// stateful `Sub`, a second clock domain with no known ratio, a yosys raw-D/EN
// latch, a coincident-edge latch/flop pair — DECLINES the whole design (the
// caller then keeps the old, honestly-refusing behavior) or errors, never
// half-transforms.
namespace livehd::single_edge {

// Outcome of one normalize() call. `applied` false + `error` false is the
// common, healthy case: the design had nothing to normalize.
struct Result {
  bool applied = false;  // the graph was rewritten
  bool error = false;    // a hard, diagnosed refusal (the caller must not proceed)
  int slots = 1;         // P: sub-steps per source clock period after the rewrite
  int latches_retyped = 0;
  int data_latches = 0;  // of those, the DATA-gated ones (a dry run counts them too)
  int flops_slotted = 0;
  // write ports gated to their memory's slot (a whole-vector select, not a
  // 1-bit AND: a write enable is `wensize` bits, one per lane)
  int mem_ports_slotted = 0;
  // Write ports whose GATED clock was folded into the write enable and whose
  // clock_pin was rebound to the gate root.
  int mem_ports_ungated = 0;
  int mems_slotted = 0;  // memories with at least one gated write port
  // FALLING-edge memories retyped to posedge, their ports rebound to the
  // reference clock and gated to the fall slot (as a negedge flop is).
  int mems_retyped = 0;
  int icg_folded = 0;  // gated clocks rewritten into a flop enable
  // Consumers served by a SAMPLED gate guard: a falling consumer of a
  // low-transparent ICG, whose gate condition is the value held across the high
  // phase rather than the live arm. One guard is shared per gate.
  int icg_held = 0;
  // GATED LATCHES whose gate is steady over their whole open window (the
  // enable latch shut on that phase): they read the enable latch's held Q.
  int icg_window_held = 0;
  // Decision 3A: same-edge readers given the latch's value AT the edge (see
  // apply_reader_forwards) instead of a rule-4 refusal.
  int reader_forwards = 0;
  // DATA-gated latches made transparent (see make_data_latch_transparent), and
  // the reader inputs moved from the held Q onto the open value.
  int data_latches_transparent = 0;
  int data_latch_reads = 0;
  // Identity of the REFERENCE clock the slots are expressed against (a graph
  // input's name when there is one; "" when the design has no clock at all).
  // A miter whose two sides normalize against DIFFERENT reference clocks is
  // being compared in two different time bases -- the same class of error as a
  // P mismatch, and not otherwise visible, because the encoder models a single
  // clock as "commits every step" and so cannot tell one clock from another.
  std::string ref_clock;
  std::string reason;  // why it was skipped / refused / what it did (for recipe_steps)
  // Distinct clock roots state commits on AFTER the rewrite: 1 unless
  // `Options::multi_clock` exported another domain.
  int clock_domains = 1;
};

struct Options {
  // Compute the plan (and therefore `slots`) WITHOUT touching the graph. How a
  // miter agrees on ONE time base: probe both sides, take the max P, then apply
  // it to both.
  bool dry_run = false;
  // Lower into this many slots even when the design's own commit classes need
  // fewer — including when its trigger is quiet. A side with nothing to lower
  // still needs the divider so it counts time the same way as its counterpart;
  // without this an all-posedge ref (P=1) against a negedge impl (P=2) is
  // compared in two different time bases, which is a guaranteed false verdict.
  int force_slots = 0;
  // Suppress the refusal diagnostics (probe callers report their own).
  bool quiet = false;
  // EXPORT unrelated clock DOMAINS instead of refusing them (ported from the d2
  // branch, 90583be13). The reference domain -- the root carrying the most
  // state -- is normalized exactly as before; an element on another root is
  // left as the plain posedge flop it is (a gated clock on it still folds into
  // its enable, relative to ITS root), and the consumer -- the verified-compiler
  // certificate, which carries a clock ordinal per element and whose Lean step
  // takes an edge vector -- reads which domain it commits on. Refused by name:
  // a latch or negedge element off the reference clock (it would need a divider
  // of its own), a data-gated latch whose enable reads another domain, and a
  // second-domain element that reads a reference-domain LATCH combinationally
  // (its edge may fall inside the latch's window, where the hardware reads the
  // latch's D and the commit-at-closing-edge model its held Q). Off by default:
  // pass/lec and sim model a second domain themselves.
  bool multi_clock = false;
  // Decision 3A: admit rule 4's same-edge (latch, flop) pairs by GUARDED READER
  // FORWARDING -- the reader alone is given the latch's value AT the edge,
  // `reset ? RV : (E ? D : Q)` -- instead of refusing them. Off by default: with
  // it off rule 4 refuses exactly as before, which pass/lec's fallback relies on.
  bool forward_same_edge = false;
  // A DATA-gated latch (its enable is logic, not a clock phase) is transparent
  // whenever the enable holds, so every reader -- a flop at the edge, an output,
  // combinational logic -- sees `reset ? RV : (E ? D : Q)`, not the held Q the
  // retyped flop keeps. On by default; `false` restores the flop-with-enable
  // lowering, which is a full cycle late on every same-cycle read.
  bool transparent_data_latch = true;
  // Lower a memory written on the FALLING edge as a negedge flop is lowered:
  // retype it to posedge, rebind its write clock to the reference root and
  // gate its write to the fall slot. Off by default, so `lhd lec` and `lhd
  // formal` keep refusing a falling-edge memory exactly as before (that verdict
  // is pinned by inou/slang/tests/memory_clock_diagnostic.sh); `lhd pass
  // single_edge` turns it on.
  bool negedge_memory = false;
  // Fold a gate that reaches state as a `Clock_cell` (Pyrope `Clock(...)`,
  // tolg's activation gate, a gated `__memory` port) as the inline `clk & en`
  // gate is folded. The fold already reads a Clock_cell (clock_op_of); this
  // makes the TRIGGER and the memory port scan see one. Off by default for the
  // same reason as `negedge_memory`: `lhd lec` keeps its own Clock_cell model
  // (pass/lec/phase_sched.cpp) until its corpus is measured with this on.
  bool clock_cell_gates = false;
};

// Normalize `g` in place. `defs` (may be empty) are the resolution-library
// bodies reachable from `g`: a `Latch` inside one of them is NOT covered by
// fixing the top graph (pass/lec/encode.cpp screens defs separately and sends a
// stateful one to the blackbox path), so they are scanned too and a stateful
// def that needs normalization declines the run.
//
// SKIP vs REFUSE. The pass only OWES a lowering for what the downstream engines
// get WRONG: a `Latch` (the encoder refuses the cell outright) and a negedge
// flop (the encoder is blind to the edge). Anything else it merely could have
// handled — most importantly a second clock domain with no known ratio — is
// SKIPPED, not refused, so pass/lec's detected-edge branch and sim's M6 model
// keep working exactly as they did. Refusing there would degrade a correct
// REFUTED into an unsupported exit, which is a regression, not fail-closed.
Result normalize(hhds::Graph* g, const std::vector<hhds::Graph*>& defs = {}, const Options& opts = {});

// Trigger only: would normalize() rewrite this design? Cheap; no mutation.
// The miter-wide rule (task page, condition 1) is that if EITHER side of a
// comparison needs normalization, BOTH are normalized — otherwise the two are
// compared in different time bases, a guaranteed false REFUTED and exactly the
// shape of the prp-v2prp2v-latch_* corpus.
[[nodiscard]] bool needed(hhds::Graph* g, const std::vector<hhds::Graph*>& defs = {});

// Gives every reader of a DATA-gated latch, except the latch's own logic, the value it has while it is open
// (`reset ? RV : (E ? D : Q)`), and keeps the cell. For a design that normalize() declines: the caller knows which
// latches are data-gated. Returns the number of reader inputs moved. `copy_budget`: see latch_copy_budget.
int open_data_latch(hhds::Graph& g, const hhds::Node_class& latch, int64_t& copy_budget);
// How many nodes the latches of `g` can copy to keep their own logic on Q.
int64_t latch_copy_budget(const hhds::Graph& g);

}  // namespace livehd::single_edge

// pass.single_edge — the Eprp surface of the above. The
// artifact the validation harness consumes: `lhd pass single_edge --top M
// lg:IN --emit-dir lg:OUT`.
class Pass_single_edge : public Pass {
public:
  explicit Pass_single_edge(const Eprp_var& var);

  static void setup();
  static void work(Eprp_var& var);
};
