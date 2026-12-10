// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass_color.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <functional>
#include <print>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>

#include "absl/strings/numbers.h"
#include "absl/strings/str_split.h"
#include "clock_gate.hpp"
#include "color_acyclic.hpp"
#include "color_cgen.hpp"
#include "color_common.hpp"
#include "fflop.hpp"
#include "color_flat.hpp"
#include "color_mincut.hpp"
#include "color_path.hpp"
#include "color_reduce.hpp"
#include "color_stats.hpp"
#include "color_synth.hpp"
#include "diag.hpp"
#include "flatten.hpp"
#include "liberty_dff.hpp"
#include "node_util.hpp"
#include "str_tools.hpp"
#include "synth_groups.hpp"
#include "synth_policy.hpp"

using namespace livehd::color;

static Pass_plugin sample("pass_color", Pass_color::setup);

Pass_color::Pass_color(const Eprp_var& var) : Pass("pass.color", var) {}

void Pass_color::setup() {
  Eprp_method m("pass.color", "Hierarchical node coloring (acyclic|cgen|synth|path|mincut|flat|reduce|clear)", &Pass_color::color);
  m.add_label_optional("alg", "algorithm: acyclic|cgen|synth|path|mincut|flat|reduce|clear", "acyclic");
  // The top module is the shared kernel `--top` flag (lhd plumbs it into the
  // `top` label), not a per-pass --set option.
  m.add_label_optional("hier", "color every unique def in the hierarchy (else only the top)", "true");
  m.add_label_optional("verbose", "print per-graph coloring statistics", "false");
  m.add_label_optional("liberty", "selected Liberty for memory/clock pin roles; lhd synth supplies synth.liberty", "");
  m.add_label_optional("stats",
                       "print the partition report (count, max/min/avg/median size, singletons, uncolored) to stderr. "
                       "A partition is one (def, color) -- the unit pass.partition emits as `<def>__c<id>`. "
                       "`--stats` is the CLI sugar for the same knob; verbose adds the per-def table",
                       "false");

  m.add_label_optional("continuous", "split each color into one id per connected region", "false");
  m.add_label_optional("keep_colored", "preserve pre-existing colors on nodes the algorithm leaves uncolored", "false");
  m.add_label_optional("cutoff", "acyclic: small-partition node-count merge cutoff", "1");
  m.add_label_optional("merge", "acyclic: enable same/one-parent partition merging", "false");
  // The mincut RNG seed is the shared kernel `lhd.seed` (lhd plumbs it into the
  // `seed` label), not a per-pass --set option.
  m.add_label_optional("iters", "mincut: how many times to run the cut", "1");
  m.add_label_optional("mincut_alg", "mincut: VieCut algorithm (vc, cactus, ...)", "vc");
  // Options only the `synth` algorithm reads are spelled pass.color.synth.<flag>
  // on the lhd CLI (lhd/lhd_kernel_internal.hpp kColorSynthFlags); the EPRP
  // label is the bare leaf either way.
  //
  // TWO DEFAULT PROFILES, selected by `mapper`. They differ ONLY in the stop_*
  // cuts, which exist to keep ABC's regions small: an abc profile cuts at
  // muxes, wide compares, large arithmetic and runtime shifters. The unate /
  // domino mapper must see whole register-to-register (clock-to-clock) cones --
  // a domino stage cannot start or end at a combinational cut -- so its profile
  // turns every stop_* off and keeps the same overlap clustering. An explicitly
  // set option always wins over either profile, which is why the stop_* labels
  // are registered WITHOUT a default: EPRP pre-fills a non-empty registered
  // default, and "omitted" must stay distinguishable from "set to true".
  m.add_label_optional("mapper",
                       "abc|usyn: the mapper whose DEFAULT profile applies. abc cuts colors at every stop_* operator "
                       "(smaller ABC regions); usyn turns the stop_* cuts off so colors run register to register, as "
                       "the unate/domino mapper needs. Explicit stop_* settings override either profile. `lhd synth` "
                       "sets this from synth.mapper",
                       "abc");
  m.add_label_optional("ctrl_cones",
                       "cones mode: merge overlapping mux/select and enable cones together, separately from data and "
                       "within max_gate; false disables. Default: true under mapper=abc, false under mapper=usyn",
                       "");
  m.add_label_optional("memory_color_first", "cones: seed memory address/data inputs first, then grow memory cones round-robin under max_gate", "false");
  m.add_label_optional("isolate_divergence",
                       "cones: isolate unique/divergent cones from structurally repeated cones during merging so "
                       "near-duplicate modules or local edits keep shared region boundaries",
                       "false");
  m.add_label_optional("stop_mux",
                       "cones: stop data colors at muxes and place muxes with control; false puts muxes in data colors "
                       "and allows their data cones to merge. Select/enable logic stays separate with ctrl_cones=true. "
                       "Default: true under mapper=abc, false under mapper=usyn",
                       "");
  m.add_label_optional("stop_arith",
                       "stop colors at large adders (>8 bits), multipliers and dividers. Default: true under "
                       "mapper=abc, false under mapper=usyn",
                       "");
  m.add_label_optional("stop_cmp",
                       "keep wide comparisons (LT/GT with an operand over 8 bits, which lower to a subtraction) at "
                       "color boundaries. false merges them into the cone that consumes them. Default: true under "
                       "mapper=abc, false under mapper=usyn",
                       "");
  m.add_label_optional("stop_shift",
                       "keep RUNTIME shifters (SHL/SRA with a non-constant amount and a result over 8 bits -- a "
                       "barrel) at color boundaries. Constant shifts are wiring and are never cut. Independent of "
                       "`ctrl_cones`: turning control grouping off never arms this on its own. Default: true under "
                       "mapper=abc, false under mapper=usyn",
                       "");
  // The ware sections follow the mapper profile too: the unate mapper covers
  // arithmetic, comparisons and shifters inline with their cone.
  m.add_label_optional("ware_arith",
                       "keep large (>8 bits) adders, multipliers and dividers as separate optimizable ware modules. "
                       "Default: true under mapper=abc, false under mapper=usyn",
                       "");
  m.add_label_optional("ware_cmp",
                       "keep wide (>8 bits) comparisons (LT/GT) as separate optimizable ware modules. Default: true under "
                       "mapper=abc, false under mapper=usyn",
                       "");
  m.add_label_optional("ware_shift",
                       "keep runtime shifters (SHL/SRA) as separate width-specialized ware modules. Default: true under "
                       "mapper=abc, false under mapper=usyn",
                       "");
  m.add_label_optional("ctrl_max_gate",
                       "optional tighter control-color size bound (predicted AIG); 0 uses max_gate. "
                       "An indivisible node above this explicit bound fails",
                       "0");
  m.add_label_optional("ctrl_min_gate", "leave control cones smaller than this predicted AIG size in data regions", "0");
  m.add_label_optional("min_color_nodes",
                       "cones mode: no color below this many nodes. A smaller control group stays in data regions; a "
                       "smaller data color joins the data color it overlaps most, even past max_gate (a soft target). "
                       "Arithmetic cuts (stop_*) stay isolated. 0 keeps every color",
                       "12");
  m.add_label_optional("reuse_min_ge",
                       "synth: a module instantiated more than once is mapped once and reused only when it holds at least "
                       "this many gate equivalents (its own logic plus the modules under it). A smaller one dissolves into "
                       "the logic around each instance, where regions and fanout trees cross its ports. A fluid flop is always "
                       "reused (lhd lec pairs it by instance). 0 reuses every repeated module",
                       "64");
  m.add_label_optional("mode",
                       "cones|synth|pipe boundary mode. cones (default) seeds one BACKWARD cone per register "
                       "din/enable and merges the most-sharing cones under `max_gate`; pipe/synth propagate one id "
                       "forward and cut at state (synth also at large arithmetic), then reshape with the min_ge/max_ge "
                       "GE window",
                       "cones");
  // The size window. Synthesis gate equivalents (synthesis_ge_weight:
  // Sub instances count ~1 -- their logic is weighed in their own def), not
  // nodes: ABC's memory scales with the BIT-BLASTED gate count, so a 200k-node
  // region of wide datapath passes any node gate and still exhausts the host.

  // Small incremental regions target a 16 GiB per-color memory budget. The
  // former 25k-GE window still produced expensive wide-datapath regions in
  // the full benchmark sweep. Start with 5k GE; this remains a soft estimate,
  // since an indivisible node can exceed the window. ABC admission and the
  // process-wide physical-memory ceiling remain independent backstops.
  // min_ge no longer has ANYTHING to do with the hierarchy. It used to double as
  // the `absorb` threshold -- inline every def below it so its logic could reach
  // a neighbour across a module boundary -- and absorb is gone: the synth
  // algorithms colour the flat view now, so crossing that boundary is the
  // default, not a size-triggered rewrite. What is left is the size window's
  // ordinary lower half, which only `synth`/`pipe` honour and which is still the
  // only thing that merges away their singleton regions.
  m.add_label_optional("min_ge",
                       "synth/pipe modes: merge a region below this many gate-equivalents into its best-connected "
                       "neighbour (0 => no lower bound). Kills singleton regions. Not honoured by `cones`, which "
                       "uses max_gate instead",
                       "500");
  m.add_label_optional("max_ge",
                       "synth mode: split a region above this many synthesis gate-equivalents (0 => no upper bound). "
                       "Default 5k synthesis GE, targeting small incremental regions and a 16 GiB per-color budget",
                       "5000");
  // cones mode's clustering threshold. A DIFFERENT unit from max_ge: predicted
  // generic-AIG size (graph/predict_abc_size.hpp), which tracks what ABC will
  // actually build. Over 1930 lhdsuite regions, synthesis GE predicted mapped
  // gates with a median error of 1.8x and a p90 of 5.6x in both directions --
  // runtime shifts 24x over (its x6 is an ABC TIME factor), Sum ~5x under,
  // register-file arrays 8-11x under. A 5k limit fragments even gray2bin's
  // small reduction network (21,177 predicted AIG nodes before optimization).
  // The 30k default keeps that cone whole; the 44-design comparison changes
  // only gray2bin and one large FIFO. This is a SOFT granularity heuristic,
  // and pass.abc's own RSS/time guards remain the admission backstop.
  m.add_label_optional("max_gate",
                       "cones mode: soft bound on a color's PREDICTED AIG size; merge the most-sharing cones "
                       "while their union stays under it, and stop a cone's walk past it. 0 = raw cones, no merge. "
                       "Distinct from max_ge, which is the GE size window of the synth/pipe modes",
                       "30000");
  m.add_label_optional("boundary_wiring",
                       "cones: expose constant bit packing, slices and sign extension inside each consuming region; "
                       "only wiring is copied, and incremental pre-bodies include the copied context",
                       "false");
  m.add_label_optional("min_gate",
                       "cones: soft lower bound in predicted AIG size; a smaller data color joins its most-sharing "
                       "connected neighbour, even past max_gate. Disconnected and explicit operator/source cuts "
                       "may remain below it. 0 disables this floor; mapped cells are not predicted AIG nodes",
                       "0");
  m.add_label_optional("flop_to_flop",
                       "cones mode: every cone walks to the register boundary and all overlapping cones merge, whatever "
                       "max_gate says, so each combinational path lies inside one color (max_gate then only bounds the "
                       "forward merge). Default: true under mapper=usyn, false under mapper=abc",
                       "");
  m.add_label_optional("convex",
                       "cones mode: max_gate is a soft bound. No cone is cut where its walk ran out of budget; colors that "
                       "feed each other, or whose boundary sits mid-way on a deep path (deep_path, deep_side), are joined "
                       "whatever the union weighs; the cap only picks among the remaining cuts. Moot under flop_to_flop",
                       "false");
  m.add_label_optional("deep_path",
                       "convex: a cut is on a deep path when the longest register-to-register path through it is at "
                       "least this percent of the deepest one in the definition (predicted levels). 0 ignores depth",
                       "60");
  m.add_label_optional("join_trials",
                       "convex: report up to this many cuts the depth rule could not decide (coloring_info "
                       "\"join_candidates\": a node on each side, their colors, the path depth in percent). `lhd synth` maps "
                       "each pair both ways and keeps the join where it is clearly better",
                       "0");
  m.add_label_optional("join_gain",
                       "`lhd synth` keeps a join_trials join when the worst arrival through the pair improves by at least "
                       "this percent over the split mapping",
                       "5");
  m.add_label_optional("join",
                       "convex: colors to fold, as node-index pairs a:b,c:d taken from a join_candidates report of the same "
                       "design",
                       "");
  m.add_label_optional("deep_side",
                       "convex: a deep-path cut only costs when both of its sides are at least this percent of the "
                       "deepest path; a cut next to a register stays a candidate",
                       "10");
  // Phase 2 of cones' merge. Spelled pass.color.synth.forward on the CLI; the
  // kernel splits a --set key at the LAST dot and pass.color.synth is a
  // registered namespace of this method.
  m.add_label_optional("forward",
                       "cones mode: after the backward overlap merge, also merge a register's color FORWARD "
                       "across its Q into the colors it drives (through `din` only, never enable/clock/reset), smallest "
                       "combined size first, while it still fits under max_gate. `pair` takes one consumer color at a "
                       "time; `all` takes the whole qualifying Q fanout as one all-or-nothing candidate. "
                       "all = default in cones mode; false = off",
                       "");
  m.add_label_optional("name_weight",
                       "in the size window, bind a region N x tighter across an ANONYMOUS crossing (one that "
                       "pass.partition would name `<op>_<nid>` -- a Mult/Div/mask intermediate) so the merge swallows it "
                       "and surviving boundaries land on STABLE names the incremental cache can reuse. 1 = off. QoR-"
                       "neutral at the default",
                       "4");
  m.add_label_optional("instance", "path: comma-separated seed instance names (forward-only)", "");
  m.add_label_optional("min_count", "reduce: occurrences a repeated subgraph needs before it is extracted as a shared def", "3");
  m.add_label_optional("min_nodes", "reduce: smallest cone (in nodes) worth extracting", "3");
  m.add_label_optional("max_nodes",
                       "reduce: split maximal fanout-free cones into disjoint sub-cones of at most this many nodes "
                       "before similarity matching (0 = keep maximal cones)",
                       "0");
  m.add_label_optional("max_pattern_ge",
                       "reduce: reject a shared pattern above this many MAPPABLE gate-equivalents (0 disables). "
                       "Bounds tiny but extremely wide arithmetic cones that max_nodes cannot see",
                       "20000");
  m.add_label_optional("min_win",
                       "reduce: required PER-SITE Verilog line win (estimated lines saved minus the instance's "
                       "ports+2). 0 disables the guard and extracts on node count alone",
                       "1");
  register_pass(m);
}

namespace {

bool parse_bool(std::string_view v) { return v != "false" && v != "0" && !v.empty(); }

// A size-window bound. A silent fallback here is a wrong ANSWER rather than a
// wrong flag: `max=200O00` (letter O) parsed leniently would read as 200, and
// pass.color would happily shred the design into thousands of tiny regions and
// report success. Same shape as pass.abc's memory refusal.
uint64_t parse_ge_bound(const Eprp_var& var, std::string_view label, std::string_view dflt) {
  const auto s = std::string{var.get(label, std::string{dflt})};
  uint64_t v = 0;
  auto* b = s.data();
  auto* e = s.data() + s.size();
  if (auto [p, ec] = std::from_chars(b, e, v); ec != std::errc{} || p != e) {
    livehd::diag::err("pass.color", "bad-size-window", "io")
        .msg("pass.color: {} must be a non-negative integer of gate-equivalents, got '{}'", label, s)
        .hint("0 disables that half of the window")
        .fatal();
  }
  return v;
}

// A plain non-negative integer label (counts). Same no-silent-fallback rule as
// parse_ge_bound: a mis-typed `min_count=3O` must not quietly become something.
uint64_t parse_count(const Eprp_var& var, std::string_view label, std::string_view dflt) {
  const auto s = std::string{var.get(label, std::string{dflt})};
  uint64_t v = 0;
  auto* b = s.data();
  auto* e = s.data() + s.size();
  if (auto [p, ec] = std::from_chars(b, e, v); ec != std::errc{} || p != e) {
    livehd::diag::err("pass.color", "bad-count", "io").msg("pass.color: {} must be a non-negative integer, got '{}'", label, s).fatal();
  }
  return v;
}

// JSON object string of the algorithm parameters (for the metadata blob).
std::string params_json(std::string_view alg, const Color_opts& opts, const Eprp_var& var, bool hier_flat) {
  std::string s = "{";
  s += std::format("\"hier\":{},", opts.hier);
  s += std::format("\"continuous\":{},", opts.continuous);
  s += std::format("\"keep_colored\":{}", opts.keep_colored);
  const char* ware_default = var.get("mapper", "abc") == "usyn" ? "false" : "true";  // the mapper profile (setup())
  s += std::format(",\"ware_arith\":{},\"ware_cmp\":{},\"ware_shift\":{}", parse_bool(var.get("ware_arith", ware_default)),
                   parse_bool(var.get("ware_cmp", ware_default)), parse_bool(var.get("ware_shift", ware_default)));

  if (alg == "acyclic") {
    s += std::format(",\"cutoff\":{},\"merge\":{}", var.get("cutoff", "1"), parse_bool(var.get("merge", "false")));
  } else if (alg == "synth") {
    // The window is recorded only for the algorithm that honors it -- printing
    // min/max under `acyclic` would claim a bound nothing enforced.
    const auto salg = std::string{var.get("mode", "cones")};
    s += std::format(",\"mode\":\"{}\",\"min_ge\":{},\"max_ge\":{},\"name_weight\":{}", salg, opts.min_ge, opts.max_ge, opts.name_weight);
    // The marker pass.partition / pass.abc key `flatten=auto` off: these colors
    // describe the FLAT design and only mean what they say once the hierarchy is
    // inlined again downstream. Recorded only when the flat coloring ACTUALLY
    // ran -- a single-def top, or `hier=false`, colors one body and its ids need
    // no re-flatten downstream.
    if (hier_flat) {
      s += ",\"hier_flat\":true";
    }
    // `stop_arith` is not a cones knob: is_arith_boundary feeds `synth`'s is_cut
    // and its preserve_arith_cuts too, so recording it only under cones would
    // leave a `mode=synth --set pass.color.synth.stop_arith=false` partition claiming
    // the default arithmetic policy. `pipe` cuts at state alone and ignores it.
    // The profile that supplied the stop_* defaults: provenance for a region
    // shape that differs between `lhd synth` mappers on the same source.
    s += std::format(",\"mapper\":\"{}\"", var.get("mapper", "abc"));
    s += std::format(",\"reuse_min_ge\":{}", parse_count(var, "reuse_min_ge", "64"));
    if (salg != "pipe") {
      s += std::format(",\"stop_arith\":{},\"stop_cmp\":{},\"stop_shift\":{}", opts.stop_arith, opts.stop_cmp, opts.stop_shift);
    }
    if (salg == "cones") {
      s += std::format(",\"ctrl_cones\":{},\"ctrl_max_gate\":{},\"ctrl_min_gate\":{}", opts.ctrl_cones, opts.ctrl_max_gate, opts.ctrl_min_gate);
      s += std::format(",\"convex\":{},\"deep_path\":{},\"deep_side\":{}", opts.convex, opts.deep_path, opts.deep_side);
      s += std::format(",\"max_gate\":{},\"flop_to_flop\":{},\"forward\":\"{}\",\"min_color_nodes\":{}", opts.max_gate, opts.flop_to_flop,
                       opts.forward.empty() ? "false" : opts.forward, opts.min_nodes);
      s += std::format(",\"min_gate\":{},\"boundary_wiring\":{},\"memory_color_first\":{}", opts.min_gate, opts.boundary_wiring, opts.memory_color_first);
      if (opts.isolate_divergence) {
        s += ",\"isolate_divergence\":true";
      }
      // Only the control walk reads it; without ctrl_cones there is no mux
      // policy to report, and printing one would claim a decision nothing made.
      if (opts.ctrl_cones) {
        s += std::format(",\"stop_mux\":{}", !opts.mux_in_data);
      }
    }
    // A color id MAY span several disconnected clouds. pass.partition keys its
    // same-color anchor union off this flag; without it the component split
    // would silently shred those back into per-cloud modules.
    //
    // A CONES color is first-wins, so an earlier owner can split a later cone in
    // two (flopB <- n1 <- n2[A] <- n3 leaves B = {flopB, n1, n3}) whatever the
    // thresholds. `synth` packs too: the GE window bin-packs isolated under-min
    // leftovers, and preserve_arith_cuts then LIFTS every wide-arithmetic node
    // (plus its constant-mask slices) back out of whatever region the window
    // merged it into, which can leave that region in two pieces. Only `pipe`,
    // which does neither, is packed solely by the window's floor.
    if (salg != "pipe" || opts.min_ge != 0) {
      s += ",\"packed\":true";
    }
  } else if (alg == "mincut") {
    s += std::format(",\"iters\":{},\"seed\":{},\"mincut_alg\":\"{}\"", var.get("iters", "1"), var.get("seed", "0"), var.get("mincut_alg", "vc"));
  } else if (alg == "path") {
    s += std::format(",\"instance\":\"{}\"", var.get("instance", ""));
  }
  // `reduce` never reaches here: it neither writes colors nor coloring_info.
  s += "}";
  return s;
}

// Can `top` be colored through a virtual flat view? Recursive hierarchy must
// not turn the optional cross-module coloring into a hard failure:
// colouring the flat view is a QoR choice, and a design that cannot be
// flattened simply falls back to the per-def colouring it always had.
//
// Recursive hierarchy cannot be inlined. Compact loops remain opaque in the
// virtual view, so their presence does not prevent ordinary module merging.
// This visits each unique definition once.
bool hierarchy_is_flattenable(hhds::Graph* top, const absl::flat_hash_map<hhds::Gid, hhds::Graph*>& gid2graph, std::string* why) {
  absl::flat_hash_set<hhds::Gid> done;
  absl::flat_hash_set<hhds::Gid> on_path;
  const auto walk = [&](auto&& self, hhds::Graph* g) -> bool {
    if (g == nullptr) {
      return true;
    }
    if (!on_path.insert(g->get_gid()).second) {
      *why = std::format("'{}' is instantiated recursively", g->get_name());
      return false;
    }
    if (!done.insert(g->get_gid()).second) {
      on_path.erase(g->get_gid());
      return true;  // already cleared through another parent
    }
    for (auto n : g->body().nodes()) {
      if (livehd::graph_util::type_op_of(n) != Ntype_op::Sub) {
        continue;
      }
      auto it = gid2graph.find(n.get_subnode_gid());
      if (it == gid2graph.end() || it->second == nullptr) {
        continue;  // body-less black box: stays an opaque instance, always fine
      }
      if (!self(self, it->second)) {
        return false;
      }
    }
    on_path.erase(g->get_gid());
    return true;
  };
  return walk(walk, top);
}

// Each algorithm hands apply_coloring its own Node2Id, so the per-def sizes are
// collected there. Color_opts carries the sink so every algorithm reports
// without each one growing a stats parameter.
void run_one(std::string_view alg, hhds::Graph* g, const Color_opts& opts, const Eprp_var& var) {
  if (alg == "acyclic") {
    Color_acyclic c(opts, str_tools::to_i(var.get("cutoff", "1")), parse_bool(var.get("merge", "false")));
    c.label(g);
  } else if (alg == "cgen") {
    Color_cgen c(opts);
    c.label(g);
  } else if (alg == "synth") {
    Color_synth c(opts, var.get("mode", "cones"));
    c.label(g);
  } else if (alg == "path") {
    Color_path c(opts, var.get("instance", ""));
    c.label(g);
  } else if (alg == "mincut") {
    Color_mincut c(opts, str_tools::to_i(var.get("iters", "1")), str_tools::to_i(var.get("seed", "0")), var.get("mincut_alg", "vc"));
    c.label(g);
  } else if (alg == "flat") {
    Color_flat c(opts);
    c.label(g);
  }
}

}  // namespace

void Pass_color::color(Eprp_var& var) {
  auto alg = std::string{var.get("alg", "acyclic")};
  auto top = std::string{var.get("top", "")};
  if (alg == "synth") {
    livehd::synth_attr::specialize_calls(var.graphs);
  }

  if (alg == "clear") {
    for (const auto& g : var.graphs) {
      if (g) {
        clear_coloring(g.get());
      }
    }
    return;
  }

  if (alg != "acyclic" && alg != "cgen" && alg != "synth" && alg != "path" && alg != "mincut" && alg != "flat" && alg != "reduce") {
    livehd::diag::err("pass.color", "bad-alg", "unsupported")
        .msg("unknown algorithm '{}' (expected acyclic|cgen|synth|path|mincut|flat|reduce|clear)", alg)
        .fatal();
  }

  // A silent fallback here is a wrong ANSWER, not a wrong flag: `mode=pipe` and
  // `mode=synth` cut at different boundaries, and a typo used to mean "synth"
  // -- so it colored, exited 0, and reported nothing.
  const auto synth_mode = std::string{var.get("mode", "cones")};
  if (alg == "synth" && synth_mode != "synth" && synth_mode != "pipe" && synth_mode != "cones") {
    livehd::diag::err("pass.color", "bad-synth-alg", "unsupported")
        .msg("unknown synth coloring mode '{}' (expected cones|synth|pipe)", synth_mode)
        .hint("cones (default): one backward cone per register din/enable, merged by shared logic under `max_gate`")
        .hint("synth: cut at state AND large arithmetic (Mult/Div, Sum wider than 8)")
        .hint("pipe: cut at state only -- one region per pipeline stage")
        .fatal();
  }

  // Resolve the default here because only cones implements forward merging.
  // Leave the registered default empty so an omitted option remains distinct
  // from explicitly requesting a forward merge under synth/pipe.
  const auto forward = std::string{var.get("forward", alg == "synth" && synth_mode == "cones" ? "all" : "false")};
  const bool forward_on = forward == "pair" || forward == "all";
  if (alg == "synth" && !forward_on && forward != "false" && forward != "off" && forward != "0") {
    livehd::diag::err("pass.color", "bad-forward", "unsupported")
        .msg("unknown forward '{}' (expected false|pair|all)", forward)
        .hint("pair: rank one Q-consumer color at a time, smallest combined size first")
        .hint("all: rank the whole qualifying Q fanout as one all-or-nothing candidate")
        .hint("forward only applies to pass.color.synth.mode=cones; it runs AFTER the backward overlap merge")
        .fatal();
  }
  if (alg == "synth" && forward_on && synth_mode != "cones") {
    livehd::diag::err("pass.color", "bad-forward", "unsupported")
        .msg("forward '{}' needs mode=cones; mode is '{}', which has no forward merge", forward, synth_mode)
        .hint("add --set pass.color.synth.mode=cones, or drop --set pass.color.synth.forward")
        .fatal();
  }

  Color_opts opts;
  opts.hier = parse_bool(var.get("hier", "true"));
  opts.verbose = parse_bool(var.get("verbose", "false"));
  const bool stats = parse_bool(var.get("stats", "false"));
  opts.continuous = parse_bool(var.get("continuous", "false"));
  opts.keep_colored = parse_bool(var.get("keep_colored", "false"));
  opts.min_ge = parse_ge_bound(var, "min_ge", "500");
  opts.max_ge = parse_ge_bound(var, "max_ge", "5000");
  opts.name_weight = std::max(1, std::atoi(std::string{var.get("name_weight", "4")}.c_str()));
  opts.max_gate = parse_ge_bound(var, "max_gate", "30000");
  opts.boundary_wiring = parse_bool(var.get("boundary_wiring", "false"));
  opts.min_gate = parse_ge_bound(var, "min_gate", "0");
  // The mapper profile supplies the stop_*, ctrl_cones, flop_to_flop and ware_*
  // DEFAULTS only (see setup()); an explicit setting of any one of them always
  // wins.
  const auto mapper = std::string{var.get("mapper", "abc")};
  if (mapper != "abc" && mapper != "usyn") {
    livehd::diag::err("pass.color", "bad-mapper", "unsupported")
        .msg("unknown mapper profile '{}' (expected abc|usyn)", mapper)
        .hint(mapper == "synth" ? "the unate-synthesis profile was renamed: use mapper=usyn"
                                : "abc cuts at every stop_* operator; usyn keeps colors register to register")
        .fatal();
    return;
  }
  const char* stop_default = mapper == "usyn" ? "false" : "true";
  opts.ctrl_cones = parse_bool(var.get("ctrl_cones", stop_default));
  opts.memory_color_first = parse_bool(var.get("memory_color_first", "false"));
  opts.isolate_divergence = parse_bool(var.get("isolate_divergence", "false"));
  if (const std::string library{var.get("liberty", "")}; !library.empty()) {
    for (const auto& cell : livehd::liberty::scan_memory_cells(library)) {
      auto& ports = opts.library_ports[cell.name];
      ports.memory = true;
      for (const auto& pin : cell.pins) {
        if (pin.address_data_input) {
          ports.data.push_back(pin.name);
        }
        if (pin.clock_input) {
          ports.clock.push_back(pin.name);
        }
      }
    }
    for (const auto& cell : livehd::liberty::scan_icg_cells(library)) {
      auto& ports = opts.library_ports[cell.name];
      ports.clock_gate = true;
      ports.clock = {cell.clk_pin, cell.en_pin};
      if (!cell.test_pin.empty()) {
        ports.clock.push_back(cell.test_pin);
      }
    }
  }
  opts.mux_in_data = !parse_bool(var.get("stop_mux", stop_default));
  opts.stop_arith = parse_bool(var.get("stop_arith", stop_default));
  opts.stop_cmp = parse_bool(var.get("stop_cmp", stop_default));
  opts.stop_shift = parse_bool(var.get("stop_shift", stop_default));
  opts.flop_to_flop = parse_bool(var.get("flop_to_flop", mapper == "usyn" ? "true" : "false"));
  opts.convex = parse_bool(var.get("convex", "false"));
  opts.deep_path = static_cast<uint32_t>(std::min<uint64_t>(parse_count(var, "deep_path", "60"), 100));
  opts.deep_side = static_cast<uint32_t>(std::min<uint64_t>(parse_count(var, "deep_side", "10"), 100));
  opts.join_trials = static_cast<uint32_t>(std::min<uint64_t>(parse_count(var, "join_trials", "0"), 1024));
  for (const auto pair : absl::StrSplit(var.get("join", ""), ',', absl::SkipEmpty())) {
    const std::vector<std::string_view> ends = absl::StrSplit(pair, ':');
    uint32_t a = 0, b = 0;
    if (ends.size() != 2 || !absl::SimpleAtoi(ends[0], &a) || !absl::SimpleAtoi(ends[1], &b)) {
      livehd::diag::err("pass.color", "bad-option", "io")
          .msg("pass.color.synth.join expects node-index pairs a:b,c:d (got '{}')", pair)
          .hint("copy the a and b of a join_candidates entry")
          .emit();
      return;
    }
    opts.join.emplace_back(a, b);
  }
  opts.ctrl_max_gate = parse_ge_bound(var, "ctrl_max_gate", "0");
  opts.ctrl_min_gate = parse_ge_bound(var, "ctrl_min_gate", "0");
  opts.min_nodes = static_cast<uint32_t>(std::min<uint64_t>(parse_count(var, "min_color_nodes", "12"), UINT32_MAX));
  if (opts.ctrl_cones && (alg != "synth" || synth_mode != "cones")) {
    opts.ctrl_cones = false;
  }
  opts.forward = forward_on ? forward : std::string{};
  // `max_gate=0` is RAW cones: no merge at all, so the forward phase never runs
  // either. Say so rather than let a `--set pass.color.synth.forward=all` sit there doing
  // nothing -- the two knobs read as independent and are not.
  if (opts.max_gate == 0 && forward_on && !var.get("forward", "").empty()) {
    livehd::diag::warn("pass.color", "forward-inert", "unsupported")
        .msg("forward '{}' is inert with max_gate=0: raw cones do not merge, in either direction", forward)
        .hint("set a nonzero pass.color.synth.max_gate to enable the backward overlap merge and the forward merge across registers")
        .emit();
  }

  if (opts.min_ge != 0 && opts.max_ge != 0 && opts.min_ge > opts.max_ge) {
    livehd::diag::err("pass.color", "bad-size-window", "io")
        .msg("pass.color: min ({}) is above max ({}): no region size satisfies the window", opts.min_ge, opts.max_ge)
        .fatal();
    return;
  }

  // `flat` is "one color for everything"; the per-region continuous split would
  // undo that, and so would the size window -- a flat region is a deliberate
  // whole-design ABC request and is never subdivided (2opt-incr ruling). Force
  // both off up front so the run and the recorded params (params_json below)
  // reflect the actual single-color behavior.
  if (alg == "flat") {
    opts.continuous = false;
    opts.min_ge = 0;
    opts.max_ge = 0;
  }

  // gid -> graph, so the hierarchy walk can resolve sub-def bodies.
  absl::flat_hash_map<hhds::Gid, hhds::Graph*> gid2graph;
  hhds::Graph* top_g = nullptr;
  for (const auto& g : var.graphs) {
    if (!g) {
      continue;
    }
    gid2graph[g->get_gid()] = g.get();
    if (top_g == nullptr && (top.empty() || g->get_name() == top)) {
      top_g = g.get();
    }
  }

  // Size warning: coloring itself is fine at any size, but a flattened design
  // this large is a landmine for a downstream ABC/LEC run (which is exactly why
  // one usually colors before synthesizing). Warn once, up front, with the real
  // count. This is a plain lazy walk of each unique def body -- no O(flat-nodes)
  // materialization (see flat_node_count). Skipped entirely when the gate is
  // disabled, so it never adds a walk to a run that did not ask for it.
  if (const uint64_t threshold = livehd::graph_util::large_design_node_threshold(); top_g != nullptr && threshold != UINT64_MAX) {
    const uint64_t nodes = livehd::graph_util::flat_node_count(top_g, [&](hhds::Gid gid) -> hhds::Graph* {
      auto it = gid2graph.find(gid);
      return it == gid2graph.end() ? nullptr : it->second;
    });
    if (nodes > threshold) {
      livehd::diag::warn("pass.color", "large-design", "unsupported")
          .msg("very large flattened design: {} nodes (over {})", nodes, threshold)
          .hint("synthesis (pass.abc) or formal (pass.lec) on a design this size may exhaust host memory")
          .hint("color into smaller regions (pass.color synth) and check them individually")
          .emit();
    }
  }

  // `reduce` is not a per-def labeling: it mines repeated cones ACROSS defs,
  // then rewrites the library in place (shared pattern defs + instance
  // splices). It owns its own orchestration and reporting, so it branches off
  // before the per-def color_def machinery.
  if (alg == "reduce") {
    std::vector<hhds::Graph*> defs;
    if (top_g != nullptr && opts.hier) {
      absl::flat_hash_set<hhds::Gid> todo;
      todo.insert(top_g->get_gid());
      for (auto inst : top_g->grouped_hierarchy().instances()) {
        todo.insert(inst.get_target_gid());
      }
      for (auto gid : todo) {
        if (auto it = gid2graph.find(gid); it != gid2graph.end()) {
          defs.push_back(it->second);
        }
      }
    } else if (top_g != nullptr) {
      defs.push_back(top_g);
    } else {
      for (const auto& g : var.graphs) {
        if (g) {
          defs.push_back(g.get());
        }
      }
    }
    // Deterministic def order => deterministic representative selection.
    std::sort(defs.begin(), defs.end(), [](hhds::Graph* a, hhds::Graph* b) { return a->get_name() < b->get_name(); });

    Reduce_opts ropts;
    ropts.min_count = parse_count(var, "min_count", "3");
    ropts.min_nodes = parse_count(var, "min_nodes", "3");
    ropts.max_nodes = parse_count(var, "max_nodes", "0");
    ropts.max_pattern_ge = parse_ge_bound(var, "max_pattern_ge", "20000");
    ropts.min_win = parse_count(var, "min_win", "1");
    ropts.verbose = opts.verbose;
    if (ropts.min_count < 2) {
      livehd::diag::err("pass.color", "bad-count", "io")
          .msg("pass.color: reduce min_count must be at least 2 (got {}): a pattern seen once has nothing to share", ropts.min_count)
          .fatal();
      return;
    }
    if (ropts.min_nodes < 1) {
      livehd::diag::err("pass.color", "bad-count", "io").msg("pass.color: reduce min_nodes must be at least 1 (got 0)").fatal();
      return;
    }
    if (ropts.max_nodes != 0 && ropts.max_nodes < ropts.min_nodes) {
      livehd::diag::err("pass.color", "bad-count", "io")
          .msg("pass.color: reduce max_nodes ({}) must be 0 or at least min_nodes ({})", ropts.max_nodes, ropts.min_nodes)
          .fatal();
      return;
    }

    Reduce_stats rst;
    if (!color_reduce(defs, ropts, &rst)) {
      return;  // diag already emitted; the library may be half-transformed
    }
    if (stats || opts.verbose) {
      // stderr on purpose: run_step dup2's fd 1 into the log file.
      std::print(stderr,
                 "[color.reduce] defs {} ({} seeded skipped); {} cones >= {} nodes; {} patterns x {} sites "
                 "({} const params); nodes -{} +{} (net {:+}); dropped: {} verify, {} port-heavy, {} oversize, {} dup-edge, "
                 "{} reuse-fragile\n",
                 rst.defs_scanned, rst.defs_skipped_seeded, rst.cones, ropts.min_nodes, rst.patterns, rst.occurrences, rst.promoted_consts, rst.nodes_deleted,
                 rst.nodes_created, static_cast<int64_t>(rst.nodes_created) - static_cast<int64_t>(rst.nodes_deleted), rst.verify_dropped,
                 rst.port_heavy_skipped, rst.oversize_skipped, rst.dup_edge_skipped, rst.reuse_refused);
    }
    // NO coloring_info rewrite: reduce neither reads nor writes node colors,
    // and clobbering the descriptor of a prior coloring (e.g. synth's
    // "packed":true, which pass.partition keys its anchor union off) would
    // corrupt a downstream partition run. The library rewrite IS the output.
    return;
  }

  // Declared here because the virtual-flatten path below fills both: it colors
  // ONE graph (the scratch flat def) and must fold its outcome into the same
  // aggregate the per-def path uses, and it must build the descriptor while the
  // flat def still exists.
  Color_stats stats_acc;
  std::string flat_info;
  std::vector<Color_opts::Join_candidate> join_candidates;  // the top's (flat) coloring only

  // ---- VIRTUAL FLATTENING -------------------------------------------------
  //
  // `synth` colors the FLAT VIEW of the hierarchy, never one def at a time.
  //
  // Why. A color is the unit ABC optimizes, and a per-def coloring can never
  // put logic from two defs in one region no matter what the knobs say -- so
  // every module boundary was silently also a region boundary. Worse, it
  // disabled the cross-register (`forward`) merge in exactly the place it was
  // needed: in a leaf module a pipeline register's Q drives an output PORT, the
  // port is a builtin outside the body walk, so the register looked like it had
  // NO fan-out and never became a forward-merge candidate. Measured on
  // logikbench `hft`: 5 defs, and every one of the 20 registers in the four leaf
  // modules was skipped for that reason.
  //
  // How. Inline the hierarchy into a SCRATCH def, color that once, and write the
  // colors back onto the original defs' nodes through the flattener's
  // node-origin map. Nothing about the live design changes -- the scratch def is
  // deleted before this returns, which is what makes it VIRTUAL. Downstream,
  // pass.partition and pass.abc see `"hier_flat":true` in the coloring
  // descriptor and flatten again (their `flatten=auto`), so a color that spans
  // modules becomes one region.
  //
  // Shared definitions retain a separate hier_color for each instance path.
  // Re-flattening reads those overrides, preserving the chosen size windows
  // and region membership even when instances of one definition differ.
  // A compact loop shares one implementation across its iterations. Keep that
  // implementation together; ordinary synthesis cuts and size windows must not
  // split the body into independently mapped regions.
  std::unordered_set<hhds::Gid> loop_bodies;
  // Loop bodies that stand for more than one occurrence: every instance they
  // hold is physically replicated, even though it is ONE Sub node.
  std::unordered_set<hhds::Gid> replicated_loop_bodies;
  if (alg == "synth") {
    for (const auto& [gid, graph] : gid2graph) {
      for (auto node : graph->body().nodes()) {
        if (node.is_loop_subnode() && gid2graph.contains(node.get_subnode_gid())) {
          loop_bodies.insert(node.get_subnode_gid());
          if (const auto loop = node.subnode_loop(); loop && loop->count > 1) {
            replicated_loop_bodies.insert(node.get_subnode_gid());
          }
        }
      }
    }
  }

  // Repeated implementations are synthesis units, not physical replicas in
  // the flat overlap view. Keep their nested definitions too, so every body
  // is colored and mapped once with its own source annotation scope.
  std::unordered_map<hhds::Gid, uint64_t> references;
  for (const auto& [gid, graph] : gid2graph) {
    for (auto node : graph->body().nodes()) {
      if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub) {
        ++references[node.get_subnode_gid()];
      }
    }
  }
  std::unordered_set<hhds::Gid> reused_bodies;
  if (alg == "synth") {
    // Mapping needs to see a latch and its clock consumers together. A
    // flop-based clock gate can be reused as a derived-clock definition.
    absl::flat_hash_map<hhds::Gid, bool> reusable_definitions;
    const auto reusable = [&](hhds::Gid gid) {
      auto [it, inserted] = reusable_definitions.try_emplace(gid, false);
      if (inserted && gid2graph.contains(gid) && !loop_bodies.contains(gid)) {
        it->second = livehd::clock_gate::classify_leaf(*gid2graph.at(gid)) != livehd::clock_gate::Leaf_kind::latch;
      }
      return it->second;
    };
    // A repeated module is worth one shared implementation when it is big enough to pay for its boundary: every port
    // of a reused definition is a cut no region, fanout tree or sizing step crosses. A one-gate wrapper instantiated
    // per bit turns one enable net into as many boundaries.
    const uint64_t reuse_min_ge = parse_count(var, "reuse_min_ge", "64");
    absl::flat_hash_map<hhds::Gid, uint64_t> definition_ge;
    const std::function<uint64_t(hhds::Gid)> ge_of = [&](hhds::Gid gid) -> uint64_t {
      if (const auto it = definition_ge.find(gid); it != definition_ge.end()) {
        return it->second;
      }
      definition_ge[gid] = 0;  // a recursive hierarchy is refused elsewhere; do not loop here
      uint64_t ge = 0;
      for (auto node : gid2graph.at(gid)->body().nodes()) {
        if (livehd::graph_util::type_op_of(node) == Ntype_op::Sub && gid2graph.contains(node.get_subnode_gid())) {
          ge += ge_of(node.get_subnode_gid());
        } else if (is_partitionable(node)) {
          ge += synthesis_ge_weight(node);
        }
        if (ge >= reuse_min_ge) {
          break;  // enough to decide
        }
      }
      return definition_ge[gid] = ge;
    };
    // A fluid flop keeps its definition whatever its size: lhd lec pairs it with fflop.v instance by instance, and a
    // retry stage dissolved into its parent is no longer one (graph/fflop.hpp).
    const auto fluid = [&](hhds::Gid gid) { return !livehd::fflop::def_family(gid2graph.at(gid)->get_name()).empty(); };
    for (const auto& [gid, count] : references) {
      if (count > 1 && reusable(gid) && (reuse_min_ge == 0 || fluid(gid) || ge_of(gid) >= reuse_min_ge)) {
        reused_bodies.insert(gid);
      }
    }
    // A definition instantiated inside a replicated loop body is reused as
    // much as one an unrolled design instantiates once per iteration: its one
    // Sub node stands for `count` physical instances. Counting Sub nodes alone
    // dissolved it into the loop body, so the netlist of the rolled source
    // lost the definition the unrolled source keeps (a gemmini PE, proven once
    // per definition by netlist LEC, became flat per-iteration logic).
    for (const auto body_gid : replicated_loop_bodies) {
      for (auto node : gid2graph.at(body_gid)->body().nodes()) {
        if (livehd::graph_util::type_op_of(node) != Ntype_op::Sub || node.is_loop_subnode()) {
          continue;
        }
        auto gid = node.get_subnode_gid();
        if (reusable(gid)) {
          reused_bodies.insert(gid);
        }
      }
    }
    std::vector<hhds::Gid> todo(reused_bodies.begin(), reused_bodies.end());
    for (size_t i = 0; i < todo.size(); ++i) {
      for (auto node : gid2graph.at(todo[i])->body().nodes()) {
        if (livehd::graph_util::type_op_of(node) != Ntype_op::Sub) {
          continue;
        }
        auto gid = node.get_subnode_gid();
        if (reusable(gid) && reused_bodies.insert(gid).second) {
          todo.push_back(gid);
        }
      }
    }
    for (auto gid : reused_bodies) {
      auto attr = gid2graph.at(gid)->get_input_node().attr(livehd::attrs::synth_policy);
      auto p = attr.has() ? livehd::synth_attr::read(attr.get()) : livehd::synth_attr::Policy{};
      p["_reuse_definition"] = {"true", 0};
      attr.set(livehd::synth_attr::write(p));
    }
  }
  auto retained_bodies = loop_bodies;
  retained_bodies.insert(reused_bodies.begin(), reused_bodies.end());
  // A module whose cells carry `synth.partition=coarse|fine` takes that profile
  // for ITS OWN coloring (the per-scope form of synth.partition): coarse is the
  // usyn profile (register-to-register cones, no cut at wide arithmetic, muxes,
  // comparisons or shifters), fine the abc one. An explicit option on the
  // command line still wins. Applied to a def and to the virtual-flat view.
  auto apply_scope_profile = [&](hhds::Graph* g, Color_opts& o) {
    if (alg != "synth") {
      return;
    }
    size_t coarse = 0, fine = 0;
    for (auto n : g->body().nodes()) {
      if (auto a = n.attr(livehd::attrs::synth_policy); a.has()) {
        const auto part = livehd::synth_attr::get(livehd::synth_attr::read(a.get()), "partition");
        coarse += part == "coarse";
        fine += part == "fine";
      }
    }
    // The graph-wide traits (ctrl_cones, flop_to_flop) follow the scope only when
    // every pinned cell agrees (a module attribute, or a virtual-flat design whose
    // pins say one thing). Mixed pins leave the run profile, and only the per-cell
    // stop_* resolution (color_common) applies.
    if ((coarse == 0) == (fine == 0)) {
      return;
    }
    const bool usyn_profile = coarse != 0;
    const auto set_default = [&](std::string_view key, bool value, bool& field) {
      if (var.get(key, "").empty()) {
        field = value;
      }
    };
    set_default("ctrl_cones", !usyn_profile && std::string{var.get("mode", "cones")} == "cones", o.ctrl_cones);
    set_default("stop_mux", usyn_profile, o.mux_in_data);  // mux_in_data == !stop_mux
    set_default("stop_arith", !usyn_profile, o.stop_arith);
    set_default("stop_cmp", !usyn_profile, o.stop_cmp);
    set_default("stop_shift", !usyn_profile, o.stop_shift);
    set_default("flop_to_flop", usyn_profile, o.flop_to_flop);
  };

  bool virtual_flat = false;
  if (alg == "synth" && opts.hier && top_g != nullptr && gid2graph.size() > 1) {
    auto* lib = top_g->get_io() ? top_g->get_io()->get_library() : nullptr;
    std::string why;
    if (lib != nullptr && !hierarchy_is_flattenable(top_g, gid2graph, &why)) {
      // Not an error: colour per def, exactly as before, and say why the regions
      // will stop at module boundaries.
      livehd::diag::warn("pass.color", "hier-flat-skipped", "unsupported")
          .msg("colouring each def separately: the hierarchy under '{}' cannot be flattened -- {}", top_g->get_name(), why)
          .hint("regions will not cross module boundaries, so a cone that spans defs stays split")
          .emit();
      lib = nullptr;
    }
    if (lib != nullptr) {
      const std::string flat_name = std::string{top_g->get_name()} + "__color_flat_tmp";
      livehd::partition::Flat_origin_map origin;
      auto flat = livehd::partition::flatten_hierarchy(top_g, lib, flat_name, &origin, false, retained_bodies);
      if (!flat) {
        return;  // diag already emitted (recursive hierarchy, replicated Sub, ...)
      }
      Def_color_sizes flat_sizes;
      Color_opts o = opts;
      o.sizes = stats ? &flat_sizes : nullptr;
      o.join_candidates = &join_candidates;  // node indices are the flat view's
      apply_scope_profile(flat.get(), o);
      run_one(alg, flat.get(), o, var);

      // Colors are only meaningful as the flat coloring, so the descriptor is
      // built from the FLAT graph (accurate region/instance counts per color)
      // while it still exists.
      flat_info
          = preserve_seeded_info(flat.get(), build_coloring_info_json(flat.get(), top_g->get_name(), alg, params_json(alg, opts, var, /*hier_flat=*/true)));

      // Write back. Clear first: a def node whose flat clone was dropped (dead
      // logic the flattener did not reach) must not keep a stale color from an
      // earlier run, and a stale color is a region membership downstream.
      for (const auto& [gid, def] : gid2graph) {
        (void)gid;
        def->attr_clear(livehd::attrs::hier_color);
        for (auto n : def->body().nodes()) {
          livehd::graph_util::del_color(n);
        }
      }
      uint64_t written = 0;
      for (auto fn : flat->body().nodes(hhds::Node_order::forward)) {
        const auto c = livehd::graph_util::node_color_of(fn);
        if (c == NO_COLOR) {
          continue;
        }
        auto it = origin.find(fn);
        if (it == origin.end()) {
          continue;  // a node the flattener minted itself (never happens today)
        }
        it->second.set_color(c);
        ++written;
      }
      lib->delete_graph(flat);
      lib->delete_graphio(flat_name);
      virtual_flat = true;
      if (stats) {
        stats_acc.add(top_g->get_name(), flat_sizes, 1);
      }
      if (opts.verbose) {
        std::print(stderr, "[color.hier] {} colored over the FLAT view of {} def(s): {} occurrence node(s) written\n", top_g->get_name(), gid2graph.size(),
                   written);
      }
    }
  }

  // One def at a time: the algorithms are per-def, so `stats` folds each def's
  // outcome into the cross-def aggregate here. Without --stats the sink stays
  // null and apply_coloring skips the tallying entirely.
  // How many times each def appears under --top. hier_range walks the structure
  // tree alone (never node_table), so this is proportional to the hierarchy
  // size, not the node count. Only `flat` reads it -- see Color_stats::report.
  absl::flat_hash_map<hhds::Gid, uint64_t> inst_cnt;
  if (stats && top_g != nullptr) {
    inst_cnt[top_g->get_gid()] = 1;  // the top is instantiated once, by definition
    for (auto inst : top_g->grouped_hierarchy().instances()) {
      ++inst_cnt[inst.get_target_gid()];
    }
  }

  auto color_def = [&](hhds::Graph* g) {
    Def_color_sizes sizes;
    Color_opts o = opts;
    o.sizes = stats ? &sizes : nullptr;
    if (g == top_g && !virtual_flat) {
      o.join_candidates = &join_candidates;
    } else {
      o.join.clear();  // the pairs name nodes of the top's coloring only
      o.join_trials = 0;
    }
    apply_scope_profile(g, o);
    if (loop_bodies.contains(g->get_gid())) {
      livehd::color::Color_flat(o).label(g);
    } else {
      run_one(alg, g, o, var);
    }
    if (stats) {
      auto it = inst_cnt.find(g->get_gid());
      stats_acc.add(g->get_name(), sizes, it == inst_cnt.end() ? 1 : it->second);
    }
  };

  if (virtual_flat) {
    // The flat view contains each loop as an opaque node. Its shared body was
    // not part of that view and still needs its single implementation color.
    for (auto gid : retained_bodies) {
      color_def(gid2graph.at(gid));
    }
  } else if (top_g != nullptr && opts.hier) {
    // Top-driven hierarchical walk: color the top plus every unique sub-def
    // reachable through the instance hierarchy (hhds hier_range yields one
    // Hier_instance per subnode at every depth). Each unique def is colored
    // once via the per-def algorithm.
    absl::flat_hash_set<hhds::Gid> todo;
    todo.insert(top_g->get_gid());
    for (auto inst : top_g->grouped_hierarchy().instances()) {
      todo.insert(inst.get_target_gid());
    }
    for (auto gid : todo) {
      auto it = gid2graph.find(gid);
      if (it != gid2graph.end()) {
        color_def(it->second);
      }
    }
  } else if (top_g != nullptr) {
    color_def(top_g);  // single-level (hier=false)
  } else {
    for (const auto& g : var.graphs) {
      if (g) {
        color_def(g.get());
      }
    }
  }

  if (stats) {
    // cones does not run apply_size_window, so min_ge/max_ge bound NOTHING about
    // the regions it produced: reporting "N region(s) under min, M over max" plus
    // "OVER-MAX regions remain -- pass.abc admission may refuse this design"
    // would claim a bound nothing enforced (the same reason the window is not
    // printed under `acyclic`). max_gate is its threshold and gets its own line.
    const bool cones = alg == "synth" && synth_mode == "cones";
    stats_acc.report(alg, opts.verbose, cones ? 0 : opts.min_ge, cones ? 0 : opts.max_ge, cones ? opts.max_gate : 0);
  }

  if (top_g != nullptr) {
    // preserve_seeded_info keeps the block-attribute members ("seeded",
    // "region_opts") alive across this rebuild (2opt-freq B).
    // Under virtual flattening the per-color region/instance counts describe the
    // FLAT design, so they were captured off the scratch def before it was
    // deleted; top_g's own body holds only the top's share of each color and
    // would under-report every one of them.
    auto info = preserve_seeded_info(
        top_g, flat_info.empty() ? build_coloring_info_json(top_g, top.empty() ? top_g->get_name() : top, alg, params_json(alg, opts, var, false)) : flat_info);
    if (!join_candidates.empty()) {
      std::string list, joined;  // depth 0 marks a pair the caller folded
      for (const auto& c : join_candidates) {
        if (c.depth == 0) {
          joined += std::format("{}{{\"a\":{},\"b\":{},\"color\":{}}}", joined.empty() ? "" : ",", c.a, c.b, c.color_a);
        } else {
          list += std::format("{}{{\"a\":{},\"b\":{},\"color_a\":{},\"color_b\":{},\"depth\":{}}}", list.empty() ? "" : ",", c.a, c.b, c.color_a, c.color_b,
                              c.depth);
        }
      }
      if (const auto close = info.rfind('}'); close != std::string::npos) {
        info.insert(close, ",\"join_candidates\":[" + list + "],\"joined\":[" + joined + "]");
      }
      if (opts.verbose || stats) {
        std::print(stderr, "color[stats]: join      undecided cut(s) [{}], folded on request [{}]\n", list, joined);
      }
    }
    set_coloring_info(top_g, info);
  }
}
