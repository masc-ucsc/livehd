// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass_formal.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "attrs.hpp"
#include "cell.hpp"
#include "diag.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "prove.hpp"
#include "query.hpp"

using namespace livehd;
namespace gu = livehd::graph_util;

static Pass_plugin plugin("pass_formal", Pass_formal::setup);

Pass_formal::Pass_formal(const Eprp_var& var) : Pass("pass.formal", var) {}

namespace {
bool truthy(std::string_view v) { return v != "false" && v != "0" && !v.empty(); }
int  to_int(std::string_view v, int dflt) {
  std::string s{v};
  if (s.empty()) {
    return dflt;
  }
  try {
    return std::stoi(s);
  } catch (...) {
    return dflt;
  }
}

// The pass's TOTAL work budget (pass.formal.question_budget), a COUNT of solver
// questions. `lhd compile` runs this pass on every definition of the design, and
// a property whose cone the prover cannot discharge burns its whole deterministic
// rlimit before answering Unknown -- on a large design that is minutes of compile
// spent to learn nothing (measured on minion: 52.5 s of a 55 s compile). The
// budget bounds that: every question (one obligation, one probe, or one batch
// engine call charged with the obligations it carries) draws it down, each one is
// itself bounded by the budget_k rlimit, and once it is gone the remaining
// obligations are not solved at all.
//
// Degrading is sound in one direction only: an unsolved obligation stays a
// RUNTIME CHECK (never elided, never a build error). The count makes WHICH
// properties get proven the same on every machine and under any load (proven
// one-hot facts reach pass.abc as don't-cares, so a wall-clock budget made the
// mapped netlist load-dependent: the old pass.formal.work_budget, retired 2026-12-02).
// Elapsed time is reported, never decides.
struct Budget {
  std::chrono::steady_clock::time_point start    = std::chrono::steady_clock::now();
  uint64_t                              total    = 0;  // questions allowed; 0 = unbounded
  uint64_t                              asked    = 0;  // questions charged so far
  int                                   skipped  = 0;  // obligations left unsolved once it ran out

  bool   bounded() const { return total > 0; }
  bool   spent() const { return bounded() && asked >= total; }
  void   charge(uint64_t questions) { asked += questions; }
  double elapsed_s() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); }
};
// The decoded fproperty instance-name attr ("<kind>\x1f<loc>\x1f<msg>"): the
// kind ("assert" | "assert_always" | "assume") plus the optional source
// location and user message carried for diagnostics.
struct Fprop {
  std::string kind = "assert";
  std::string loc;
  std::string msg;
};
Fprop fprop_parts(const hhds::Node_class& node) {
  Fprop f;
  auto  nm = node.attr(hhds::attrs::name);
  if (!nm.has()) {
    return f;
  }
  std::string s{nm.get()};
  auto        p1 = s.find('\x1f');
  if (p1 == std::string::npos) {
    f.kind = s;
    return f;
  }
  f.kind  = s.substr(0, p1);
  auto p2 = s.find('\x1f', p1 + 1);
  if (p2 == std::string::npos) {
    f.loc = s.substr(p1 + 1);
    return f;
  }
  f.loc = s.substr(p1 + 1, p2 - p1 - 1);
  f.msg = s.substr(p2 + 1);
  return f;
}

// Does any DEFINITION reachable from `roots` (through Sub bodies) hold an
// assume-kind fproperty? A definition-level scan, O(definition nodes): the
// hierarchy contract preflight only ever solves assumptions, so without one it
// has nothing to do -- yet its design-wide occurrence census walks every root's
// virtually-flat hierarchy in forward (topological) order to find out. On minion
// that walk alone was ~9 s of a ~12 s pass.formal; the pass's wall-clock budget
// (compile.formal.work_budget, 10 s) then ran out part-way through the per-module
// obligations, and WHICH Hotmux checks were left as `runtime_check` moved from
// run to run with machine load (minion_compile_incremental's cold compiles were
// not reproducible).
bool any_assume_reachable(const std::vector<std::shared_ptr<hhds::Graph>>& roots) {
  absl::flat_hash_set<hhds::Gid> seen;
  std::vector<hhds::Graph*>      work;
  for (const auto& g : roots) {
    if (g != nullptr && seen.insert(g->get_gid()).second) {
      work.push_back(g.get());
    }
  }
  // Keep the shared_ptrs alive while their raw pointers sit in `work`.
  std::vector<std::shared_ptr<hhds::Graph>> held;
  while (!work.empty()) {
    auto* g = work.back();
    work.pop_back();
    for (auto node : g->body().nodes()) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      auto sio = node.get_subnode_io();
      if (sio == nullptr) {
        continue;
      }
      if (sio->get_name() == gu::fproperty_module_name) {
        if (livehd::lec::is_assume_kind(fprop_parts(node).kind)) {
          return true;
        }
        continue;
      }
      if (auto child = node.get_subnode_graph(); child && seen.insert(child->get_gid()).second) {
        work.push_back(child.get());
        held.push_back(std::move(child));
      }
    }
  }
  return false;
}

// A refuted property (the solver found a definitive counterexample). Per
// 2f-formal the FAIL is RECORDED but the compile CONTINUES (non-fatal .emit()),
// and the caller keeps the runtime check without ever eliding it or using it to
// optimize. The proof reasons over free module inputs (and any cut register
// state) in ISOLATION, so a different top-level instantiation may constrain them
// and flip the result -> the hint says so. A surprising refutation may instead
// be a compiler bug worth reporting (so a human / coding agent can check).
void report_refuted(std::string_view code, const std::string& what, std::string_view module, const std::string& loc,
                    const std::string& msg, const formal::Query_out& out) {
  std::string detail;
  if (!loc.empty()) {
    detail += " at " + loc;
  }
  if (!msg.empty()) {
    detail += ": " + msg;
  }
  std::string cex = out.witness.empty() ? std::string{} : (" (counterexample: " + out.witness + ")");
  std::string hint
      = out.stateful ? "checked over free module inputs and free (cut) register state in isolation; a different top-level "
                       "instantiation, or an unreachable register state, may explain it — re-check at the intended top, or "
                       "report a compiler bug if it should already hold"
                     : "checked over free module inputs in isolation; a different top-level instantiation may constrain them so "
                       "it holds — re-check at the intended top, or report a compiler bug if it should already hold";
  if (code == "assume-refuted") {
    hint += "; fix the binding, rewrite the contract as assume_nocheck, or set formal.assume_check=false";
  }
  // Deferred: record + fail the build, but let the pipeline finish so cgen still
  // emits the design with the failing property kept as a runtime check.
  livehd::diag::err("pass.formal", code, "comptime").msg("{} in '{}'{}{}", what, module, detail, cex).hint(hint).deferred().emit();
}

// A REACHABLE-from-reset refutation found by the shared BMC engine (mode=normal,
// 2f-formal rebase). Unlike the single-frame free-state refute, the witness is
// reachable from reset within the compile budget, so it is a genuine violation
// (no "may be unreachable" caveat). Recorded as a deferred (non-fatal) error so
// the pipeline finishes with the failing check kept at runtime.
void report_refuted_reachable(std::string_view code, const std::string& what, std::string_view module, const std::string& loc,
                              const std::string& msg, const std::string& witness, int cycle) {
  std::string detail;
  if (!loc.empty()) {
    detail += " at " + loc;
  }
  if (!msg.empty()) {
    detail += ": " + msg;
  }
  std::string cex
      = witness.empty() ? std::string{} : (" (counterexample from reset @ cycle " + std::to_string(cycle) + ": " + witness + ")");
  livehd::diag::err("pass.formal", code, "comptime")
      .msg("{} in '{}'{}{}", what, module, detail, cex)
      .hint(
          "reachable from reset within the compile budget (BMC), so this is a genuine violation — fix the design, narrow "
          "it with a proven assume, or intend it as a runtime check; a deeper/unreachable case would not error")
      .deferred()
      .emit();
}

// A property that was NOT confirmed-real (or was downgraded) is kept as a runtime
// check and reported as a LOUD `DEFERRED` warning (never silently masked) — the
// build still passes. Reasons, in priority order: the user downgraded refutations
// with on_refute=warn; a refutation in a non-top (instantiated) module = "not
// enough top"; a refutation resting on possibly-unreachable register state
// (fast/induction, needs BMC); or simply undecided (budget/unknown).
void warn_deferred(bool enabled, std::string_view code, std::string_view subject, std::string_view module,
                   const formal::Query_out& out, bool is_top, bool downgraded) {
  if (!enabled) {
    return;
  }
  std::string m{module};
  if (out.verdict == formal::Verdict::Refuted && downgraded) {
    livehd::diag::warn("pass.formal", code, "comptime")
        .msg(
            "DEFERRED: {} in '{}' is refuted but downgraded to a warning by --set compile.formal.on_refute=warn; "
            "kept as a runtime check",
            subject,
            m)
        .attr("graph", m)
        .emit();
  } else if (out.verdict == formal::Verdict::Refuted && !is_top) {
    livehd::diag::warn("pass.formal", code, "comptime")
        .msg(
            "DEFERRED: {} in '{}' refuted only in module-isolation — its inputs are constrained by a parent "
            "instantiation (not enough top); kept as a runtime check",
            subject,
            m)
        .attr("graph", m)
        .emit();
  } else if (out.verdict == formal::Verdict::Refuted) {
    livehd::diag::warn("pass.formal", code, "comptime")
        .msg(
            "DEFERRED: {} in '{}' refuted only under a possibly-unreachable register state — kept as a runtime check "
            "(use --set compile.formal.mode=normal for a BMC check)",
            subject,
            m)
        .attr("graph", m)
        .emit();
  } else {
    livehd::diag::warn("pass.formal", code, "comptime")
        .msg("DEFERRED: {} in '{}' could not be proven — kept as a runtime check", subject, m)
        .attr("graph", m)
        .emit();
  }
}
}  // namespace

void Pass_formal::setup() {
  Eprp_method m("pass.formal",
                "Single-design formal property checks (assert / assume / Hotmux one-hotness) on the cvc5 prover",
                &Pass_formal::work);
  m.add_label_optional("mode",
                       "none|fast|normal — none skips; fast=induction (trusts combinational refutations, defers stateful ones); "
                       "normal=BMC-intent (also trusts stateful refutations)",
                       "normal");
  m.add_label_optional("on_refute",
                       "error|warn — a refutation at the top boundary fails the build (error, default) or is downgraded "
                       "to a warning (warn). A proven/passing property is always sound; only a 'fail' can be spurious.",
                       "error");

  m.add_label_optional("budget_k", "deterministic per-query cvc5 rlimit = budget_k * cone-node-count (0 = default 256)", "0");
  m.add_label_optional("bmc_bound",
                       "mode=normal BMC-from-reset unroll depth (default 4, tiny): caps how deep a REACHABLE refute is "
                       "confirmed; the 1-induction rung proves unbounded invariants regardless. Raise to catch deeper bugs",
                       "4");
  m.add_label_optional("reset",
                       "mode=normal authoritative reset input spec (name[:lo|:hi], comma-separated; else auto-detect). "
                       "When no reset is detected the BMC starts from free state, so a refute is NOT treated as reachable",
                       "");
  m.add_label_optional("cone_max", "skip (defer to runtime) cones larger than this many nodes (0 = default 50000)", "0");
  m.add_label_optional("question_budget",
                       "TOTAL number of solver questions this pass may ask, across every definition and every obligation "
                       "(an obligation, a probe, or a batch engine call charged per obligation it carries; each question is "
                       "itself bounded by the budget_k rlimit); 0 = unbounded. Its OWN budget, unrelated to formal.work_budget (which "
                       "belongs to `lhd formal verify` / `lhd lec`): this one bounds how much of a COMPILE property checking may "
                       "cost. Once it is spent the remaining obligations are not solved and stay runtime checks (sound -- nothing "
                       "is elided on an unsolved property). A count, so the result is the same on every machine and under any load. "
                       "Default 5600 = the retired 10 s wall budget at the measured ~560 questions/s (ternip, 2026-12-02)",
                       "5600");
  m.add_label_optional("warn_deferred", "true|false warn whenever any obligation is deferred to runtime", "true");
  m.add_label_optional("warn_onehot", "true|false warn on a deferred Hotmux one-hot check", "true");
  m.add_label_optional("warn_assert", "true|false warn on a deferred assert", "true");
  m.add_label_optional("warn_vacuous",
                       "true|false warn when a property's `if`/`match` guard can NEVER be true, so the property is "
                       "never exercised (formal-vacuous-guard). Its own knob on purpose: warn_deferred/warn_assert "
                       "silence 'could not prove' NOISE, while this reports DEAD CODE — a project that quiets the "
                       "former still wants the latter. `lhd formal verify` sets it false for its own design load, "
                       "because the verify tier re-derives the same fact per obligation with a richer report and "
                       "fails vacuous obligations; without that both tiers would emit the same diagnostic code twice",
                       "true");
  m.add_label_optional("warn_assume", "true|false warn on a deferred assume", "true");
  m.add_label_optional("assume_check",
                       "INTERNAL compile mirror of canonical formal.assume_check: false keeps assumptions active but "
                       "treats all of them as assume_nocheck",
                       "true");
  m.add_label_optional("hier_preflight",
                       "internal load gate: top-rooted child-assumption discharge (formal verify disables it because "
                       "its deeper property engine is authoritative)",
                       "true");
  m.add_label_optional("active",
                       "internal compile-cache filter: comma-separated graph names to check while the complete design remains "
                       "visible for hierarchy/root classification",
                       "");
  register_pass(m);
}

void Pass_formal::work(Eprp_var& var) {
  const std::string_view mode = var.get("mode", "normal");
  if (mode == "none") {
    return;  // opt-out: --set compile.formal.mode=none
  }
  if (mode != "fast" && mode != "normal") {
    livehd::diag::err("pass.formal", "bad-mode", "comptime")
        .msg("pass.formal mode must be none|fast|normal, got '{}'", mode)
        .emit();
    return;
  }
  // Engine semantics (mirrors LEC's IND vs BMC), NOT a clause-budget knob:
  //   fast   = induction: the Prover cuts flops/memories as free inputs, so a
  //            PROVEN holds for every reachable state (sound) and a purely
  //            COMBINATIONAL refutation is exact. But a refutation whose cone cut
  //            a flop/memory ("stateful") may rest on an unreachable state, so
  //            fast DEFERS it to a runtime check — confirming it needs BMC.
  //   normal = BMC-intent: also trusts stateful refutations. (Today this is still
  //            the induction over-approximation — the real BMC unroll engine is
  //            not built yet — so a stateful counterexample carries the existing
  //            "may be unreachable" caveat. A future BMC mode confirms reachability.)
  // budget_k/cone_max are independent of the mode (0 = built-in default); the
  // default budget already discharges the easy combinational obligations.
  const bool trust_stateful_refute = (mode == "normal");

  // on_refute: a PROVEN property is always sound, so only a "fail" (refutation)
  // can be spurious. At the committed top boundary a refutation FAILS the build
  // (error, default); `warn` downgrades every refutation to a warning — the escape
  // hatch when a design is checked without enough top context.
  const std::string_view on_refute = var.get("on_refute", "error");
  if (on_refute != "error" && on_refute != "warn") {
    livehd::diag::err("pass.formal", "bad-on-refute", "comptime")
        .msg("pass.formal on_refute must be error|warn, got '{}'", on_refute)
        .emit();
    return;
  }
  const bool                       downgrade_refute = (on_refute == "warn");
  absl::flat_hash_set<std::string> active_graphs;
  {
    std::string_view text = var.get("active", "");
    while (!text.empty()) {
      const auto comma = text.find(',');
      auto       name  = text.substr(0, comma);
      if (!name.empty()) {
        active_graphs.emplace(name);
      }
      if (comma == std::string_view::npos) {
        break;
      }
      text.remove_prefix(comma + 1);
    }
  }
  // An explicit --top names the committed design boundary, so that graph is always
  // treated as a root for the FAIL decision (even if a parent that happens to be
  // in the same compilation instantiates it).
  const std::string_view designated_top = var.get("top", "");

  formal::Prove_options opts;
  const int             budget_k = to_int(var.get("budget_k", "0"), 0);
  const int             cone_max = to_int(var.get("cone_max", "0"), 0);
  opts.budget_k                  = budget_k > 0 ? budget_k : 256;
  opts.cone_max                  = cone_max > 0 ? cone_max : 50000;

  // The pass's TOTAL solver budget (see `struct Budget`): a count of questions.
  // No per-query wall cap (Prove_options::timeout_ms stays 0): the budget_k
  // rlimit bounds each question deterministically.
  Budget budget;
  {
    const std::string text = std::string{var.get("question_budget", "5600")};
    char*             end  = nullptr;
    errno                  = 0;
    const auto n           = std::strtoull(text.c_str(), &end, 10);
    const bool ok          = !text.empty() && text[0] != '-' && end != nullptr && *end == '\0' && errno == 0;
    if (!ok) {
      livehd::diag::err("pass.formal", "bad-question-budget", "io")
          .msg("pass.formal question_budget must be a non-negative count of solver questions, got '{}'", text)
          .emit();
      return;
    }
    budget.total = n;
  }

  // mode=normal BMC-from-reset unroll depth (2f-formal): a TINY bound — the
  // single-frame base case plus enough free cycles that shallow reachable
  // violations surface within a compile-safe budget. The 1-induction rung proves
  // UNBOUNDED invariants regardless of it; the bound only caps how deep a
  // REACHABLE refute is confirmed (deeper bugs stay runtime checks, never a false
  // error). Raise it to confirm deeper violations at the cost of compile time.
  const int bmc_bound = std::max(1, to_int(var.get("bmc_bound", "4"), 4));

  const bool warn_def    = truthy(var.get("warn_deferred", "true"));
  const bool warn_onehot = warn_def && truthy(var.get("warn_onehot", "true"));

  // "Not enough top": a graph that some Sub instantiates is a SUBMODULE whose
  // inputs are constrained by its parent, so a refutation found over its free
  // ports in isolation is NOT a confirmed bug — it is reported as a loud warning,
  // never a build failure. Only a ROOT graph (nothing instantiates it — the real
  // design boundary, incl. an explicit --top) can fail the build on a refutation.
  absl::flat_hash_set<hhds::Gid> instantiated_gids;
  for (auto& gp2 : var.graphs) {
    auto* g2 = gp2.get();
    if (g2 == nullptr) {
      continue;
    }
    for (auto node : g2->body().nodes(hhds::Node_order::forward)) {
      if (gu::type_op_of(node) == Ntype_op::Sub) {
        if (auto gid = node.get_subnode_gid(); gid != hhds::Gid_invalid) {
          instantiated_gids.insert(gid);
        }
      }
    }
  }
  // A def whose instances pass.legalize inlined (false hierarchy loop) has no
  // Sub left, but it is still a submodule: its body now runs inside the caller.
  {
    absl::flat_hash_set<std::string> inlined;
    for (auto& gp2 : var.graphs) {
      if (gp2 == nullptr) {
        continue;
      }
      auto attr = gp2->get_input_node().attr(livehd::attrs::legalize_inlined);
      if (!attr.has()) {
        continue;
      }
      std::string_view encoded = attr.get();
      while (!encoded.empty()) {
        const auto end = encoded.find('\n');
        if (auto name = encoded.substr(0, end); !name.empty()) {
          inlined.emplace(name);
        }
        if (end == std::string_view::npos) {
          break;
        }
        encoded.remove_prefix(end + 1);
      }
    }
    for (auto& gp2 : var.graphs) {
      if (gp2 != nullptr && inlined.contains(std::string(gp2->get_name()))) {
        instantiated_gids.insert(gp2->get_gid());
      }
    }
  }

  // R2 hierarchy contract preflight. The semantic view is the selected top
  // virtually flattened: every descendant fproperty occurrence is encoded with
  // its REAL call-site bindings, so `leaf.assume(a==3)` may be discharged by a
  // grandparent that eventually binds 3. This is assumptions/assertions only,
  // not a modular hierarchical-verify scheduler; LEC owns that scheduler. The
  // occurrence-aware result is nevertheless the same representation that the
  // future verify scheduler can consume.
  //
  // A property lives once in its definition but can occur many times. Mark
  // the definition-level fproperty `proven` only when EVERY reached occurrence
  // is proven unbounded. An unchecked occurrence stays a live constraint; one
  // refuted/unknown checked assumption is a build error.
  //
  // Definition-level assumes the preflight discharged. The flat pass below
  // leaves them alone (see the MARK note): they are proven for the design, and
  // module-alone re-proof cannot see the binding that proved them.
  using Prop_key = std::pair<hhds::Gid, hhds::Nid>;
  auto prop_key  = [](const hhds::Node_class& n) { return Prop_key{n.get_graph()->get_gid(), n.get_debug_nid()}; };
  absl::flat_hash_set<Prop_key> hier_discharged;
  // No assumption anywhere below the roots: the preflight below solves nothing
  // and discharges nothing, so skip its whole-hierarchy occurrence walks (see
  // any_assume_reachable -- they otherwise dominate the pass budget).
  if (truthy(var.get("hier_preflight", "true")) && any_assume_reachable(var.graphs)) {
    struct Hier_prop_state {
      hhds::Node_class node;  // the definition-level fproperty to discharge
      int              total     = 0;
      int              proven    = 0;
      bool             unchecked = false;
      bool             failed    = false;
      bool             child     = false;  // reached below the root (an instance path), i.e. under a parent binding
    };
    // hhds::Node_class hashes and compares on raw_nid ALONE (nids are per-body
    // and start small, so two module bodies collide routinely). Every other user
    // keys within one graph; this is the one map filled from a CROSS-GRAPH
    // occurrence walk, so key on (gid, nid) or unrelated properties alias into a
    // single entry and only one of them is ever discharged.
    absl::flat_hash_map<Prop_key, Hier_prop_state> hier_props;
    absl::flat_hash_map<hhds::Gid, hhds::Graph*>   sub_lib;
    for (auto& gp2 : var.graphs) {
      if (gp2) {
        sub_lib[gp2->get_gid()] = gp2.get();
      }
    }
    auto is_designated_top = [&](hhds::Graph* g) {
      std::string_view gname = g->get_name();
      auto             dot   = gname.rfind('.');
      std::string_view gmod  = dot == std::string_view::npos ? gname : gname.substr(dot + 1);
      return (!designated_top.empty() && (gname == designated_top || gmod == designated_top))
             || (designated_top.empty() && !instantiated_gids.contains(g->get_gid()));
    };
    // Every fproperty occurrence of `g` whose `cond` is actually driven, in the
    // encoder's own occ walk order (what prove_properties correlates against).
    auto prop_occurrences = [](hhds::Graph* g) {
      std::vector<hhds::Occurrence_node> out;
      for (auto pn : g->occurrences(nullptr).nodes(hhds::Node_order::forward)) {
        if (gu::type_op_of(pn) != Ntype_op::Sub) {
          continue;
        }
        auto sio = pn.get_subnode_io();
        if (sio == nullptr || sio->get_name() != gu::fproperty_module_name) {
          continue;
        }
        const auto cond_pid  = sio->get_input_port_id("cond");
        bool       connected = false;
        // "cond is actually driven" is an EXISTENCE test over the sink's drivers,
        // and BOTH readers here are load-bearing. inp_sorted_pins() is the walk
        // the retired inp_edges() presented: node-as-pin (port 0) FIRST, then
        // ascending port id. The RAW inp_pins() is NOT a substitute — hhds keeps
        // port 0 as the node itself, so that list omits it outright and is
        // unordered. And the PLURAL get_driver_pins() is what answers the
        // question: a `cond` sink pin that exists but contributes no driver must
        // not count as connected, while any number of drivers counts once.
        // Stopping at the cond pin matches the edge walk's `break`, since port
        // ids are unique per node and no later pin can be `cond` either.
        for (auto sink : pn.inp_sorted_pins()) {
          if (sink.get_port_id() != cond_pid) {
            continue;
          }
          connected = !sink.get_driver_pins().empty();
          break;
        }
        if (connected) {
          out.push_back(pn);
        }
      }
      return out;
    };

    // Design-wide occurrence census. The preflight below only SOLVES under the
    // designated top, but a definition-level fproperty can also be reached
    // through a DIFFERENT root; discharging it after proving one root's bindings
    // would silently drop the constraint from the other (and from the module's
    // own flat pass). The census walk is structural — no solver — so count every
    // root and discharge only a definition whose every occurrence was proven.
    absl::flat_hash_map<Prop_key, int> design_occ;
    for (auto& root_sp : var.graphs) {
      auto* root = root_sp.get();
      if (root == nullptr || (instantiated_gids.contains(root->get_gid()) && !is_designated_top(root))) {
        continue;
      }
      for (const auto& occ : prop_occurrences(root)) {
        ++design_occ[prop_key(occ.base_node())];
      }
    }

    for (auto& root_sp : var.graphs) {
      auto* root = root_sp.get();
      if (root == nullptr || !is_designated_top(root)) {
        continue;
      }
      // Collect FIRST: a design with no contract ASSUMPTION must not pay for a
      // whole-design SMT encode + solve, and an assert-only design is the common
      // compile. The verdict correlation below is POSITIONAL over the encoder's
      // own occ walk, so the vector itself must keep every occurrence (asserts
      // included) — only the decision to solve at all is filtered here. The two
      // filters agree by construction: lec reports kind=="assume" for exactly
      // the occurrences is_assume_kind() accepts.
      auto occurrences = prop_occurrences(root);
      int  assumes     = 0;
      for (const auto& occ : occurrences) {
        assumes += livehd::lec::is_assume_kind(fprop_parts(occ.base_node()).kind) ? 1 : 0;
      }
      if (assumes == 0) {
        continue;
      }
      if (budget.spent()) {
        // No budget left to encode + solve a whole-design contract preflight.
        // Nothing is discharged, so every contract stays a live runtime check --
        // the same conservative outcome as the correlation-mismatch path below.
        // Only the assumes count: they are the obligations this preflight owns
        // (the asserts in the vector are there for positional correlation).
        budget.skipped += assumes;
        continue;
      }
      budget.charge(static_cast<uint64_t>(assumes));  // one batch engine call carrying `assumes` obligations
      livehd::lec::Lec_options ho;
      ho.engine  = "bmc";
      ho.solver  = "cvc5";
      ho.bound   = bmc_bound;
      ho.work_budget = 0;  // no wall cap: the rlimit below bounds each checkSat, the question budget bounds the pass
      ho.compile_resource_limit
          = static_cast<int>(std::min<long long>(static_cast<long long>(std::max(1, opts.budget_k)) * 4096, 1'000'000'000));
      ho.partitions     = 1;
      ho.split          = "none";
      ho.state_pairing  = false;
      ho.assume_check   = truthy(var.get("assume_check", "true"));
      ho.ignore_assumes = false;
      // Same reset spec as the assert path below: without it the preflight cuts
      // the state free from cycle 0 and refutes true constraints (e.g. `cnt < 8`
      // on a reset-to-zero counter) at an unreachable initial state — exactly
      // what the `reset` knob exists to prevent.
      ho.reset_cycles   = 1;
      ho.phase          = "after_reset";
      ho.reset          = std::string{var.get("reset", "")};
      auto hr           = livehd::lec::prove_properties(root, ho, &sub_lib);

      if (occurrences.size() != hr.props.size()) {
        // The encoder refused (an unmodeled cell, an unorderable cone) or returned a
        // partial result. The correlation is POSITIONAL, so a mismatch means we
        // cannot say which verdict belongs to which property. Skipping the root
        // is conservative — nothing is discharged, every contract stays live as
        // a runtime check — so it must not fail an otherwise valid compile.
        livehd::diag::warn("pass.formal", "hier-property-correlation", "internal")
            .msg("hierarchy contract preflight skipped for '{}': {} occurrence(s), {} result(s)",
                 root->get_name(),
                 occurrences.size(),
                 hr.props.size())
            .hint("contracts stay active; `lhd formal verify` / `lhd lec` still adjudicate them")
            .emit();
        continue;
      }
      for (size_t i = 0; i < occurrences.size(); ++i) {
        const auto& pr = hr.props[i];
        if (pr.kind != "assume") {
          continue;  // hierarchy preflight owns contract assumptions only
        }
        if (pr.instance.empty() && pr.aclass == "input") {
          // The root's OWN IO assume: nothing above the root binds it, and the
          // flat pass below checks it in this very frame, so it is not a child
          // contract of this preflight (one diagnostic, never a "child" twin).
          continue;
        }
        auto& st = hier_props[prop_key(occurrences[i].base_node())];
        st.node  = occurrences[i].base_node();
        ++st.total;
        st.child |= !pr.instance.empty();
        if (livehd::lec::is_unchecked_assume_class(pr.aclass)) {
          st.unchecked = true;
          continue;
        }
        if (pr.verdict == livehd::lec::Verdict::Proven && pr.unbounded) {
          ++st.proven;
          continue;
        }
        st.failed              = true;
        const std::string path = pr.instance.empty() ? std::string{root->get_name()} : pr.instance;
        // A refute whose trace may rest on a free blackbox output
        // (cex_free_box) is still REFUTED-cex for `formal verify`, but the
        // compile tier keeps its conservative wording for it: "could not be
        // proven", exactly as before the engine stopped demoting it.
        if (pr.verdict == livehd::lec::Verdict::Refuted && !hr.cex_free_box) {
          livehd::diag::err("pass.formal", "assume-refuted", "comptime")
              .msg("child assume{} is refuted at hierarchy occurrence '{}'", pr.loc.empty() ? std::string{} : " at " + pr.loc, path)
              .hint("fix the binding, rewrite the contract as assume_nocheck, or set formal.assume_check=false")
              .deferred()
              .emit();
        } else {
          livehd::diag::err("pass.formal", "assume-unproven", "comptime")
              .msg("child assume{} could not be proven at hierarchy occurrence '{}'",
                   pr.loc.empty() ? std::string{} : " at " + pr.loc,
                   path)
              .hint("make the parent establish it, rewrite it as assume_nocheck, or set formal.assume_check=false")
              .deferred()
              .emit();
        }
      }
    }
    std::vector<std::pair<hhds::Node_class, bool>> discharged;  // (node, proven only under a parent binding)
    for (const auto& [key, st] : hier_props) {
      const auto it           = design_occ.find(key);
      const int  design_total = (it == design_occ.end()) ? st.total : it->second;
      // st.total == design_total: every occurrence the design has was reached and
      // proven here. Fewer means some parent outside the preflight roots still
      // binds this contract, so the obligation is NOT discharged for the design.
      if (st.total > 0 && st.proven == st.total && st.total == design_total && !st.unchecked && !st.failed) {
        discharged.emplace_back(st.node, st.child);
      }
    }
    // MARK, do not delete. The discharged contract is recorded on the node as
    // `proven`, which is the channel consumers already read: cgen elides the
    // runtime check off it (inou/cgen/cgen_verilog.cpp) and verify/LEC
    // re-adjudicate off it. Deleting the node destroyed that -- an attribute a
    // downstream consumer wants, thrown away to save a handful of nodes -- and
    // made a read-only pass a structural one.
    //
    // The kind is kFormalAssumeHier, not kFormalAssume: the proof holds under
    // the parents' bindings in THIS design, so LEC of the child on its own must
    // not turn it into a hypothesis (pass/lec/encode.cpp). And the flat pass
    // below must skip these nodes: proving them again in module isolation --
    // where the parent's binding is absent -- would stamp a runtime_check on
    // top of the proof and un-elide the check it just discharged.
    //
    // A ROOT's OWN assume (every occurrence has an empty instance path) has no
    // parent binding: the preflight proved it over the root's free inputs from
    // its initial state, which is exactly the frame a module-alone LEC or verify
    // starts from. So it is a plain proven invariant (kFormalAssume) and LEC may
    // use it as a hypothesis -- the way a cleanup states "this state register is
    // one-hot" instead of copying a reference's unreachable corner case
    // (suggestions6 1.6). Stamping it Hier made LEC drop a proven fact.
    for (auto& [node, child] : discharged) {
      gu::set_proven(node, child ? gu::kFormalAssumeHier : gu::kFormalAssume);
      hier_discharged.insert(prop_key(node));
    }
  }

  for (auto& gp : var.graphs) {
    auto* g = gp.get();
    if (g == nullptr) {
      continue;
    }
    if (!active_graphs.empty() && !active_graphs.contains(std::string(g->get_name()))) {
      continue;
    }
    // is_top: the graph is a design boundary — the explicit --top (by module
    // name, tolerating a "unit." prefix, even when something instantiates it) or
    // any root no Sub instantiates, whether or not --top names another module:
    // nothing above an uninstantiated root binds its inputs, so a refuted assert
    // or plain assume there fails the build like one in the top.
    std::string_view gname       = g->get_name();
    auto             dot         = gname.rfind('.');
    std::string_view gmod        = (dot == std::string_view::npos) ? gname : gname.substr(dot + 1);
    const bool       matches_top = !designated_top.empty() && (gname == designated_top || gmod == designated_top);
    const bool       is_top      = matches_top || !instantiated_gids.contains(g->get_gid());
    formal::Prover   prover(g, opts);

    // Every solver question of this graph goes through `ask`: it re-arms the
    // prover with what is LEFT of the pass budget, and once that is gone it stops
    // asking at all and returns the default Query_out (Unknown) -- so the walks
    // below still run and still stamp each obligation as a kept runtime check,
    // they just stop paying cvc5 for an answer.
    // `obligation` says whether a skip costs the design a kept runtime check
    // (an assert / assume / one-hot question) or is merely a diagnostic probe
    // (the vacuity sweep); only the former is counted in the summary.
    auto ask = [&](auto&& query, bool obligation = true) -> formal::Query_out {
      if (budget.spent()) {
        budget.skipped += obligation ? 1 : 0;
        return {};
      }
      budget.charge(1);
      return query();
    };
    // A deferred obligation is normally worth one warning each ("could not be
    // proven"). Out of budget it is not: the pass stopped asking, and the ONE
    // summary at the end of the pass says so. Silence the per-obligation noise.
    auto say_deferred = [&](bool enabled) { return enabled && !budget.spent(); };

    // Built-in obligation: a Hotmux's controls must be mutually exclusive. Collect
    // first so attribute writes never perturb the forward_class walk.
    std::vector<hhds::Node_class> hotmuxes;
    for (auto node : g->body().nodes(hhds::Node_order::forward)) {
      // A Hotmux already stamped one-hot is discharged: cprop's Mux_sharing builds
      // its Hotmuxes over the paths of a binary Mux tree (exclusive by
      // construction) and stamps them, as this pass does with a proof. Asking cvc5
      // again only re-proves it -- or, when the path conjunctions are deep, gives
      // up and DEMOTES a proven Hotmux to a runtime check (XiangShan DecodeUnit:
      // one ~2 s undecided query was the whole pass, every compile).
      if (gu::type_op_of(node) == Ntype_op::Hotmux
          && !(gu::has_proven(node) && gu::proven_of(node) == gu::kFormalOnehot)) {
        hotmuxes.push_back(node);
      }
    }
    // MEMO on the control vector. The one-hotness question depends ONLY on the
    // controls, so two Hotmuxes over the same control set are the same SMT
    // query. `unique if` lowering makes that the common case rather than a
    // coincidence: upass.tolg's lower_unique_merge builds one merge Hotmux per
    // written variable, all sharing the branch's control list, so minion's
    // intpipe_decode carries 8848 Hotmuxes over ONE identical 320-control list.
    // Unmemoized that is 8848 byte-identical cvc5 solves at ~72 ms each:
    // measured 10.16 s of a 14.0 s compile, with 8710 obligations then
    // ABANDONED when the 10 s budget ran out and demoted to runtime checks.
    // Memoized it is one solve, and every Hotmux gets a real verdict.
    //
    // Keyed on the control pins' Class_index in pid order -- identity, not a
    // structural hash, so a hit means the SAME pins and needs no confirmation.
    absl::flat_hash_map<std::vector<uint64_t>, formal::Query_out> onehot_memo;
    for (auto& node : hotmuxes) {
      std::vector<hhds::Pin_class> controls;
      std::vector<uint64_t>        memo_key;
      for (const auto& [control, value] : gu::hotmux_inputs(node).arms) {
        controls.push_back(control);
        memo_key.push_back(static_cast<uint64_t>(control.get_class_index().value));
      }
      formal::Query_out out;
      if (auto it = onehot_memo.find(memo_key); it != onehot_memo.end()) {
        out = it->second;
      } else {
        out = ask([&] { return prover.are_exclusive(controls); });
        onehot_memo.emplace(std::move(memo_key), out);
      }
      if (out.verdict == formal::Verdict::Proven) {
        gu::set_proven(node, gu::kFormalOnehot);  // one-hotness obligation discharged
      } else if (out.verdict == formal::Verdict::Refuted && is_top && (trust_stateful_refute || !out.stateful)
                 && !downgrade_refute) {
        // FAIL: a concrete assignment activates two or more controls at once, in
        // a ROOT module (no missing top context). Record a (non-fatal) compile
        // error and continue; keep the runtime check and never elide it or expose
        // the controls as don't-cares to pass.abc (a refuted property is unsound
        // to optimize with).
        report_refuted("onehot-violated",
                       "two or more Hotmux controls can be active at once (overlapping `unique if`/`match`)",
                       g->get_name(),
                       "",
                       "",
                       out);
        gu::set_runtime_check(node, gu::kFormalOnehot);
      } else {
        // Undecided, a non-top module ("not enough top"), or (fast) a stateful
        // refutation -> keep the runtime check + a loud DEFERRED warning.
        gu::set_runtime_check(node, gu::kFormalOnehot);
        warn_deferred(say_deferred(warn_onehot),
                      "onehot-deferred",
                      "Hotmux control exclusivity",
                      g->get_name(),
                      out,
                      is_top,
                      downgrade_refute);
      }
    }

    // --- User obligations materialized by tolg: fproperty Sub-nodes ---
    // (assert / assert_always / assume). Collect first so attr writes don't
    // perturb the forward_class walk.
    std::vector<hhds::Node_class> props;
    for (auto node : g->body().nodes(hhds::Node_order::forward)) {
      if (gu::type_op_of(node) != Ntype_op::Sub) {
        continue;
      }
      auto sio = node.get_subnode_io();
      if (sio && sio->get_name() == gu::fproperty_module_name) {
        props.push_back(node);
      }
    }
    const bool warn_assume  = warn_def && truthy(var.get("warn_assume", "true"));
    const bool assume_check = truthy(var.get("assume_check", "true"));
    const bool warn_vacuous = truthy(var.get("warn_vacuous", "true"));
    const bool warn_assert  = warn_def && truthy(var.get("warn_assert", "true"));

    // Pass 1: prove each assume INDEPENDENTLY (no hypotheses, so no circular
    // self-proof). Only PROVEN assumes become hypotheses for the asserts below
    // (sound: proven facts) and are exposed to pass.abc as don't-cares.
    std::vector<hhds::Pin_class>  proven_assumes;
    // Set when a hypothesis was ACCEPTED WITHOUT PROOF (assume_nocheck or
    // formal.assume_check=false). Such a hypothesis can be false — or jointly
    // contradictory — so the elisions it enables are conditional and the
    // obligations must stay in the persisted graph for `lhd formal verify` /
    // `lhd lec` to re-adjudicate.
    bool                          unchecked_hypotheses = false;
    // The assume NODES stamped proven WITHOUT proof: assume_nocheck /
    // assume_check=false. Individually-proven assumes are all true in the design
    // simultaneously, so a joint contradiction can only come from this set — and
    // only this set has to be retracted below.
    std::vector<hhds::Node_class> unchecked_assume_nodes;
    for (auto& node : props) {
      auto parts = fprop_parts(node);
      if (!livehd::lec::is_assume_kind(parts.kind)) {
        continue;
      }
      auto cond = gu::get_driver_of_sink_name(node, "cond");
      if (cond.is_invalid()) {
        continue;
      }
      if (hier_discharged.contains(prop_key(node))) {
        if (gu::has_proven(node) && gu::proven_of(node) == gu::kFormalAssume) {
          proven_assumes.push_back(cond);  // a root-own invariant the preflight proved: a sound hypothesis
        }
        // Discharged top-rooted, at every occurrence, by the preflight above.
        // Neither re-proved here (the binding that proved it is in the parent,
        // not in this module) nor used as a hypothesis for this module's own
        // asserts: the old code deleted the node before this loop ever saw it,
        // and that is the behavior to preserve.
        continue;
      }
      const bool explicit_nocheck = parts.kind == "assume_nocheck";
      if (!assume_check || explicit_nocheck) {
        gu::set_proven(node, gu::kFormalAssumeUnchecked);  // accepted, NOT proven: lec discloses it as unchecked
        proven_assumes.push_back(cond);
        unchecked_assume_nodes.push_back(node);
        unchecked_hypotheses = true;
        if (warn_assume) {
          livehd::diag::warn("pass.formal", "formal-unchecked-assume", "comptime")
              .msg("assume in '{}'{} is active but UNCHECKED ({})",
                   g->get_name(),
                   parts.loc.empty() ? std::string{} : " at " + parts.loc,
                   assume_check ? "assume_nocheck" : "formal.assume_check=false")
              .hint("verification and LEC verdicts are conditional on this unchecked constraint")
              .emit();
        }
        continue;
      }
      // Every plain assume is an obligation (docs 05-assert), a selected-top IO
      // one included: a top has no parent that could establish it, so over its
      // free inputs it is refuted unless it is a tautology. The
      // environment-contract spelling is assume_nocheck (above).
      auto out = ask([&] { return prover.is_true(cond); });
      if (out.verdict == formal::Verdict::Proven) {
        gu::set_proven(node, gu::kFormalAssume);
        proven_assumes.push_back(cond);  // only PROVEN assumes become hypotheses (sound)
      } else if (out.verdict == formal::Verdict::Refuted && is_top && (trust_stateful_refute || !out.stateful)
                 && !downgrade_refute) {
        // FAIL: the assumed contract can be false at a ROOT boundary. Record +
        // continue; keep the runtime check and do NOT add it as a hypothesis (a
        // refuted assume must never optimize, or every assert/abc query built on
        // it is unsound).
        report_refuted("assume-refuted",
                       "assume is refuted (a concrete input makes it false)",
                       g->get_name(),
                       parts.loc,
                       parts.msg,
                       out);
        gu::set_runtime_check(node, gu::kFormalAssume);
      } else {
        // Undecided, a non-top module ("not enough top"), or (fast) a stateful
        // refutation: the declared contract is kept as a runtime check (never a
        // hypothesis) + a loud DEFERRED warning.
        gu::set_runtime_check(node, gu::kFormalAssume);
        warn_deferred(say_deferred(warn_assume), "assume-deferred", "assume", g->get_name(), out, is_top, downgrade_refute);
      }
    }
    for (auto& c : proven_assumes) {
      prover.assume(c);  // sound hypotheses for the assert queries
    }
    // A CONTRADICTORY hypothesis set proves EVERYTHING: `assume_nocheck(a < 4)`
    // plus `assume_nocheck(a >= 4)` would discharge a knowingly-false assert and
    // elide its runtime check. Proven assumes are consistent by construction (the
    // design realizes them), but nothing establishes that for the unchecked ones,
    // so probe once — the same guard pass/lec applies before trusting an
    // assumption-conditioned verdict — and drop them all on a confirmed
    // contradiction so every assert below stays a runtime check.
    //
    // WARNING severity, deliberately: this tier fully degrades (the hypotheses
    // are dropped and every stamp retracted below), so nothing unsound persists,
    // and an error here would poison the diag sink and abort the recipe BEFORE
    // the tier that must adjudicate — `lhd lec` compiles both sides through this
    // very pass, and its second side's tolg gate trips on any recorded error, so
    // pass.lec never got to reject the pair as CONTRADICTORY
    // (lec_design_assume_test). The flows that consume the assumptions re-probe
    // and hard-fail on their own: pass/lec/encode.cpp re-activates the
    // assume_nocheck pair BY SPELLING (surviving the retraction), lec's queries
    // reject the UNSAT set as CONTRADICTORY, and `lhd formal verify` turns the
    // vacuous verdict into a usage error (lhd_kernel_formal.cpp).
    // Out of budget this probe is skipped, which is safe HERE and only here: it
    // exists to stop a contradictory hypothesis set from proving an assert
    // vacuously, and past this line every assert query is short-circuited to
    // Unknown, so no proof can happen for it to poison. The `proven` stamp on the
    // unchecked assumes does survive into the persisted graph, and `lhd lec` /
    // `lhd formal verify` re-probe the set and reject it themselves.
    const bool probe_consistency = unchecked_hypotheses && !budget.spent();
    if (probe_consistency) {
      budget.charge(1);  // the consistency probe is a solve too
    }
    if (probe_consistency && !prover.assumes_consistent()) {
      livehd::diag::warn("pass.formal", "assume-contradiction", "comptime")
          .msg("the active assumptions of '{}' are jointly unsatisfiable: every assertion would prove vacuously", g->get_name())
          .hint("fix the contradicting assume(s); until then the assumptions are ignored and assertions stay runtime checks")
          .emit();
      prover.clear_assumes();
      // Dropping the solver hypotheses is not enough: the unchecked assumes were
      // already stamped `proven`, and EVERY downstream consumer reads that
      // attribute off the persisted graph — cgen elides their runtime check
      // (cgen_verilog.cpp), and pass/lec/encode.cpp seeds prop_active_assume from
      // it, so a later `lhd lec` would assert this known-UNSAT pair. Retract the
      // stamp so the promise made by the hint above ("the assumptions are ignored
      // and assertions stay runtime checks") holds outside pass.formal too.
      for (auto& an : unchecked_assume_nodes) {
        gu::clear_proven(an);
        gu::set_runtime_check(an, gu::kFormalAssume);
      }
    }

    // R1 Phase 2 — ANTECEDENT vacuity at the COMPILE tier. A property written
    // inside an `if`/`match` arm lowers to `guard implies cond` (upass.tolg
    // lower_cassert), and tolg also leaves the RAW guard on the fproperty's
    // diagnostic-only `guard` sink. If that guard can never be true the
    // obligation proves trivially and its runtime check is elided — correct, but
    // the user wrote a check that can never run, so say so on the flow they
    // actually run (`lhd compile`), not only under `lhd formal verify`.
    //
    // `prover.is_false` is exactly the right question and exactly the right
    // frame: it quantifies over FREE state and inputs, which OVER-approximates
    // the reachable states, so Proven ⇒ the guard is never true in any reachable
    // state either. No false positives, and no dependence on a bound — the same
    // reason `prove_properties` asks this over a free frame instead of over its
    // unrolled window.
    auto warn_vacuous_guard = [&](const hhds::Node_class& node, const Fprop& parts) {
      // Own knob, NOT warn_assert: warn_deferred/warn_assert exist to silence
      // "could not prove" NOISE, while this reports DEAD CODE. A project that
      // quiets the former still wants the latter, and gating them together made
      // `lhd compile` and `lhd formal verify` disagree about whether the same
      // source is clean.
      if (!warn_vacuous) {
        return;
      }
      // Resolve the guard driver by WALKING the node's sink PINS, never via
      // get_driver_of_sink_name: an UNGUARDED fproperty has no `guard` sink pin
      // at all, and asking for a pin that was never created aborts in a dbg
      // build ("get_pin: requested pin was not created"). Since most properties
      // are unguarded, that is the common path, not the corner case.
      auto sio = node.get_subnode_io();
      if (sio == nullptr || !sio->has_input("guard")) {
        return;
      }
      const auto      guard_pid = sio->get_input_port_id("guard");
      hhds::Pin_class guard;
      // inp_sorted_pins() is the SORTED reader that replaced inp_edges(): it
      // yields the node-as-pin (port 0) FIRST and then ascending port id, and it
      // yields only CONNECTED pins. The raw inp_pins() would not do — it drops
      // port 0 and has no order. The PLURAL get_driver_pins() is the other
      // load-bearing half: the singular get_driver_pin() quietly returns
      // drivers.front() with its multi-driver assert compiled out under NDEBUG,
      // so it hides rather than reports a `guard` sink that somehow gained a
      // second driver. Taking the first driver is what the edge walk's `break`
      // took, and leaving the whole walk at the guard pin is what that same
      // `break` did (port ids are unique per node, so nothing later matches).
      for (const auto& in_pin : node.inp_sorted_pins()) {
        if (in_pin.get_port_id() != guard_pid) {
          continue;
        }
        for (const auto& in_drv : in_pin.get_driver_pins()) {
          guard = in_drv;
          break;
        }
        break;
      }
      if (guard.is_invalid()) {
        return;  // unguarded property: nothing to ask, nothing to pay
      }
      if (ask([&] { return prover.is_false(guard); }, /*obligation=*/false).verdict != formal::Verdict::Proven) {
        return;
      }
      livehd::diag::warn("pass.formal", "formal-vacuous-guard", "comptime")
          .msg(
              "VACUOUS: {} in '{}'{}{} sits in an `if`/`match` arm whose guard can NEVER be true, so it is never "
              "exercised — the branch is dead. Fix the guard condition or drop the branch.",
              parts.kind,
              g->get_name(),
              parts.loc.empty() ? std::string{} : " at " + parts.loc,
              parts.msg.empty() ? std::string{} : " \"" + parts.msg + "\"")
          .emit();
    };

    // Pass 2: prove asserts / assert_always.
    //
    // The pre-rebase single-frame Prover engine, as a per-obligation proof:
    // PROVEN -> elide; (only when allow_refute_error) a trusted top-level refute
    // -> a non-fatal error + kept runtime check; else keep the runtime check + a
    // DEFERRED warning. mode=fast uses it directly (a stateful refute may be an
    // unreachable state, so trust_stateful_refute is false there); mode=normal
    // uses it ONLY to recover a free-state proof under the proven assumes that the
    // BMC engine left undecided (never hard-erroring — the BMC engine is
    // authoritative on reachability and did not confirm a reachable violation).
    auto prove_assert_prover = [&](const hhds::Node_class& node, const Fprop& parts, bool allow_refute_error) {
      auto cond = gu::get_driver_of_sink_name(node, "cond");
      if (cond.is_invalid()) {
        return;
      }
      uint32_t code = (parts.kind == "assert_always") ? gu::kFormalAssertAlways : gu::kFormalAssert;
      auto     out  = ask([&] { return prover.is_true(cond); });
      if (out.verdict == formal::Verdict::Proven) {
        gu::set_proven(node, code);  // cgen elides the runtime check
      } else if (allow_refute_error && out.verdict == formal::Verdict::Refuted && is_top && (trust_stateful_refute || !out.stateful)
                 && !downgrade_refute) {
        report_refuted("assert-refuted",
                       parts.kind + " is refuted (a concrete input makes it false)",
                       g->get_name(),
                       parts.loc,
                       parts.msg,
                       out);
        gu::set_runtime_check(node, code);  // keep: never elide a failing assert
      } else {
        gu::set_runtime_check(node, code);
        warn_deferred(say_deferred(warn_assert), "assert-deferred", parts.kind, g->get_name(), out, is_top, downgrade_refute);
      }
    };

    if (mode != "normal") {
      // mode=fast: single-frame induction over free (cut) state (unchanged).
      for (auto& node : props) {
        auto parts = fprop_parts(node);
        if (!livehd::lec::is_assume_kind(parts.kind)) {
          prove_assert_prover(node, parts, /*allow_refute_error=*/true);
        }
      }
    } else if (budget.spent()) {
      // mode=normal, but the budget is gone: encoding the whole design for the BMC
      // engine is the expensive half and it would buy nothing. Take the same
      // degrade the correlation-mismatch path takes -- the single-frame Prover,
      // which `ask` short-circuits to Unknown, so every obligation is stamped a
      // kept runtime check.
      for (auto& node : props) {
        auto parts = fprop_parts(node);
        if (!livehd::lec::is_assume_kind(parts.kind)) {
          prove_assert_prover(node, parts, /*allow_refute_error=*/true);
        }
      }
    } else {
      // mode=normal (2f-formal rebase): the shared BMC-from-reset + 1-induction
      // engine (lec::prove_properties) is THE assert engine. Prove every
      // obligation of g at once under a deterministic rlimit (no forks, no
      // wall-clock — reproducible across build modes), then map each verdict back
      // to its fproperty node via the encoder's occ walk and apply the stateful
      // verdict ladder:
      //   1-induction PROVEN (unbounded)          -> elide (every cycle of every bound);
      //   BMC-from-reset REFUTED in the post-reset window at a ROOT -> a genuine
      //       reachable violation -> hard (deferred) error + kept runtime check;
      //   else (bounded-only / Unknown / prologue-only / blackbox-gated / non-top)
      //       -> recover a free-state proof under the proven assumes with the
      //       single-frame Prover (never lose a pre-rebase elision), else keep + defer.
      budget.charge(props.size());  // one batch engine call carrying every obligation of g
      livehd::lec::Lec_options po;
      po.engine       = "bmc";  // single strategy, in-process (never fork in compile)
      po.solver       = "cvc5";
      po.bound        = bmc_bound;  // tiny BMC depth + the 1-induction step
      po.reset_cycles = 1;
      po.phase        = "after_reset";
      po.work_budget      = 0;  // no wall cap: the rlimit bounds each checkSat, the question budget bounds the pass
      po.compile_resource_limit
          = static_cast<int>(std::min<long long>(static_cast<long long>(std::max(1, opts.budget_k)) * 4096, 1'000'000'000));
      po.witness = true;
      po.partitions     = 1;  // no case-split forks
      po.split          = "none";
      po.state_pairing  = false;
      po.ignore_assumes = true;                               // proven assumes recovered by the Prover fallback below
      po.reset          = std::string{var.get("reset", "")};  // authoritative reset spec (else auto-detect)

      auto pres = livehd::lec::prove_properties(g, po);

      // Replay the encoder's fproperty walk to align pres.props (occ order) with
      // g's fproperty nodes. Without a sub_lib the encoder treats sub-instances as
      // opaque free boxes (not descended), so only g's own top-level fproperties
      // are emitted -> 1:1 by index. A size mismatch (unexpected hierarchy) leaves
      // the map unused and falls back to the pre-rebase Prover engine.
      std::vector<hhds::Occurrence_node> occ_nodes;
      for (auto pn : g->occurrences(nullptr).nodes(hhds::Node_order::forward)) {
        if (gu::type_op_of(pn) != Ntype_op::Sub) {
          continue;
        }
        auto sio = pn.get_subnode_io();
        if (sio == nullptr || sio->get_name() != gu::fproperty_module_name) {
          continue;
        }
        auto cond_pid  = sio->get_input_port_id("cond");
        bool connected = false;
        // Same "cond is actually driven" existence test as prop_occurrences
        // above, spelled the SAME way on purpose — the two filters must agree or
        // the positional correlation slips. Both halves are load-bearing:
        // inp_sorted_pins() reproduces the retired inp_edges() walk (node-as-pin
        // port 0 first, then ascending port id) where the raw inp_pins() would
        // omit port 0 and lose the order, and the PLURAL get_driver_pins() is
        // what decides the question, since a `cond` sink pin can exist while
        // contributing no driver.
        for (auto sink : pn.inp_sorted_pins()) {
          if (sink.get_port_id() != cond_pid) {
            continue;
          }
          connected = !sink.get_driver_pins().empty();
          break;
        }
        if (connected) {
          occ_nodes.push_back(pn);
        }
      }

      if (occ_nodes.size() != pres.props.size()) {
        // Correlation failed (unexpected hierarchy / encode divergence): degrade
        // to the pre-rebase Prover engine rather than risk mis-marking a node.
        for (auto& node : props) {
          auto parts = fprop_parts(node);
          if (!livehd::lec::is_assume_kind(parts.kind)) {
            prove_assert_prover(node, parts, /*allow_refute_error=*/true);
          }
        }
      } else {
        for (size_t k = 0; k < occ_nodes.size(); ++k) {
          auto& node = occ_nodes[k];
          if (node.get_graph() != g) {
            continue;  // a descended sub-instance fproperty: its own module's visit owns it
          }
          const auto& pr = pres.props[k];
          if (pr.kind == "assume") {
            continue;  // assumes are proven independently in Pass 1 (Prover)
          }
          Fprop parts;
          parts.kind    = pr.kind;
          parts.loc     = pr.loc;
          parts.msg     = pr.msg;
          uint32_t code = (pr.kind == "assert_always") ? gu::kFormalAssertAlways : gu::kFormalAssert;
          if (pr.verdict == livehd::lec::Verdict::Proven && pr.unbounded) {
            gu::set_proven(node.base_node(), code);  // inductive -> holds forever -> elide
          } else if (pr.verdict == livehd::lec::Verdict::Refuted && !pres.cex_free_box && pr.refuted_at >= pres.reset_hold
                     && pres.reset_detected && is_top && !downgrade_refute) {
            // A reset prologue actually pinned the initial state, so the BMC CEX
            // is genuinely reachable from reset -> a real violation. Without a
            // detected reset (pres.reset_detected == false) the flops start FREE,
            // so the witness may be an unreachable initial state: fall through to
            // the deferred path rather than fail a possibly-correct build.
            report_refuted_reachable("assert-refuted",
                                     pr.kind + " is refuted (a reachable state makes it false)",
                                     g->get_name(),
                                     pr.loc,
                                     pr.msg,
                                     pr.witness,
                                     pr.refuted_at);
            gu::set_runtime_check(node.base_node(), code);
          } else {
            prove_assert_prover(node.base_node(), parts, /*allow_refute_error=*/false);
          }
        }
      }
    }

    // R1 Phase 2 — one antecedent-vacuity sweep, AFTER whichever engine above
    // decided the verdicts, so it runs exactly once per node in every mode
    // (fast, normal, and normal's correlation-failure fallback) instead of being
    // threaded through all three call sites. It never touches a verdict or an
    // elision: a dead guard leaves the obligation genuinely true, it just means
    // the user wrote a check that can never run.
    for (auto& node : props) {
      auto parts = fprop_parts(node);
      if (!livehd::lec::is_assume_kind(parts.kind)) {
        warn_vacuous_guard(node, parts);
      }
    }

    // A proved assert has no remaining obligation, and the `proven` attribute is
    // how that is recorded: cgen elides the runtime check off it, and verify/LEC
    // re-adjudicate it against their own assumptions. That attribute is stamped
    // where the proof happens; nothing is removed from the graph here.
    //
    // This used to delete the inert fproperty node as well. It was the one place
    // pass.formal edited the design rather than annotating it, and it threw away
    // a marker downstream passes consume -- the reason the `proven` channel
    // exists in the first place.
  }

  // ONE line for the whole pass, not one per obligation: the per-obligation
  // "could not be proven" warnings are silenced once the budget is gone (they
  // would all say the same thing), so this is the only place that reports it.
  // A warning, not an error -- nothing unsound happened, the design just kept
  // runtime checks a longer budget might have discharged.
  // Stats only (the decision is the count): LHD_FORMAL_QUESTIONS=1 prints what the pass asked and how long it took
  // (how compile.formal.question_budget was calibrated; a debugging aid, never read by the pass).
  if (budget.asked > 0 && std::getenv("LHD_FORMAL_QUESTIONS") != nullptr) {
    std::fprintf(stderr,
                 "[pass.formal] %llu solver questions asked in %.2fs (question_budget %llu)\n",
                 static_cast<unsigned long long>(budget.asked),
                 budget.elapsed_s(),
                 static_cast<unsigned long long>(budget.total));
  }
  if (budget.skipped > 0) {
    livehd::diag::warn("pass.formal", "budget-exhausted", "comptime")
        .msg(
            "the property-checking budget of {} solver questions was spent ({} asked, {:.1f}s elapsed): {} "
            "obligation(s) were not solved and stay runtime checks",
            budget.total,
            budget.asked,
            budget.elapsed_s(),
            budget.skipped)
        .hint(
            "raise it with --set compile.formal.question_budget=<count> (0 = unbounded), or skip the pass with --set "
            "compile.formal.mode=none")
        .emit();
  }
}
