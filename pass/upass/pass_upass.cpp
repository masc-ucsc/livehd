// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass_upass.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <deque>
#include <format>
#include <memory>
#include <print>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bench.hpp"
#include "diag.hpp"
#include "io_port_rules.hpp"
#include "log.hpp"  // LHD_LOG developer tracing on the "upass" channel
#include "range_bits.hpp"
#include "str_tools.hpp"
#include "upass_aeg.hpp"
#include "upass_attributes.hpp"  // NOLINT: ensures plugin "attributes" is linked
#include "upass_bitwidth.hpp"    // NOLINT: ensures plugin "bitwidth" is linked
#include "upass_constprop.hpp"
#include "upass_func_extract.hpp"  // front-end lambda split (2g)
#include "upass_pipe.hpp"
#include "upass_runner.hpp"
#include "upass_semacheck.hpp"  // NOLINT: ensures plugin "semacheck" is linked
#include "upass_ssa.hpp"
#include "upass_timecheck.hpp"
#include "upass_tolg.hpp"
#include "upass_typecheck.hpp"  // NOLINT: ensures plugin "typecheck" is linked
#include "upass_verifier.hpp"

static Pass_plugin sample("pass.upass", Pass_upass::setup);

namespace {
std::vector<std::string> parse_order_csv(std::string_view txt_view) {
  std::string txt(txt_view);
  std::vector<std::string> out;
  std::size_t pos = 0;

  while (pos <= txt.size()) {
    auto next = txt.find(',', pos);
    auto part = txt.substr(pos, next == std::string::npos ? txt.size() - pos : next - pos);

    part.erase(part.begin(), std::find_if(part.begin(), part.end(), [](unsigned char c) { return !std::isspace(c); }));
    part.erase(std::find_if(part.rbegin(), part.rend(), [](unsigned char c) { return !std::isspace(c); }).base(), part.end());

    if (!part.empty()) {
      out.emplace_back(std::move(part));
    }
    if (next == std::string::npos) {
      break;
    }
    pos = next + 1;
  }

  return out;
}

// Abort pass.upass with a REPORTED reason. The diagnostics sink is the only
// channel the CLI reads (it renders pretty or JSON per --diag-fmt, and
// classify_engine_failure lifts the record into the result envelope); a bare
// stdout print lands in the per-step log the kernel captures fd 1 into, where
// the user never sees it.
[[noreturn]] void fail_upass_runtime(std::string_view code, std::string_view category, std::string_view msg) {
  livehd::diag::err("pass.upass", code, category).msg("{}", msg).fatal();
}

// Abort after the specific diagnostics have ALREADY been emitted: a summary
// record here would double the error count and bury the per-item ones.
[[noreturn]] void abort_upass_runtime(std::string_view msg) { throw std::runtime_error(std::string(msg)); }

// uPass_constprop consults this registry only while pass.upass is running.
// Keeping owning Lnast pointers in its static map until process teardown both
// retains an imported forest unnecessarily and lets Lnast/Source_locator
// destruction run after HHDS static infrastructure has started shutting down.
// Scope it to the pass, including exceptional exits.
class Constprop_registry_scope {
public:
  explicit Constprop_registry_scope(const std::vector<std::shared_ptr<Lnast>>& lnasts) { uPass_constprop::set_function_registry(lnasts); }
  ~Constprop_registry_scope() { uPass_constprop::clear_function_registry(); }

  Constprop_registry_scope(const Constprop_registry_scope&) = delete;
  Constprop_registry_scope& operator=(const Constprop_registry_scope&) = delete;
};

// Parse a non-negative integer option. Returns -1 on absent/empty/invalid
// to match the "don't check" sentinel used by the verifier.
int parse_expected_count(const upass::Options_map& opts, std::string_view key) {
  auto it = opts.find(std::string{key});
  if (it == opts.end() || it->second.empty()) {
    return -1;
  }
  int value = -1;
  const auto* begin = it->second.data();
  const auto* end = begin + it->second.size();
  auto r = std::from_chars(begin, end, value);
  if (r.ec != std::errc() || r.ptr != end) {
    return -1;
  }
  return value;
}

// User ruling 2026-09-28 (28): a FULLY TYPED `mod`/`pipe` is one module, so
// the KIND and range its body derived for an UNTYPED scalar output (the walk's
// value kind, and upass.bitwidth's bw_meta published as the walk ended)
// become that output's type. Every caller walked after it (the queue walks
// such a callee first) checks its call sites against that range instead of an
// unknown one (ruling 21), and lnast.tolg declares the port that wide, so a
// parent reads the width its child really has. A bool output stays a bool
// (strict bool, ruling 2): its [0,1] range never makes it an integer. A
// template's specialization keeps its outputs untyped (per call site), and an
// output nothing bounded (or of any other kind) stays opaque.
void export_derived_output_ranges(Lnast& ln, const uPass_runner& runner) {
  const auto kind = ln.get_lambda_kind();
  if (ln.is_template() || !ln.get_minters().empty() || (kind != "mod" && kind != "pipe")) {
    return;
  }
  const auto& ranges = ln.bw_meta().ranges;
  for (auto& e : ln.io_meta().outputs) {
    if ((e.kind != Io_kind::none && e.kind != Io_kind::integer) || e.bits != 0 || e.has_range || e.wide_range_min || e.has_deferred_bound()
        || !e.type_name.empty() || e.array_size != 0 || e.elem_bits != 0) {
      continue;  // typed, or not a scalar
    }
    const auto vk = runner.value_kind(e.name);
    if (vk == upass::Kind::boolean) {
      e.kind = Io_kind::boolean;  // exactly what upass.ssa harvests for `o:bool`
      continue;
    }
    const auto it = ranges.find(e.name);
    if (vk != upass::Kind::integer || it == ranges.end() || it->second.is_unbounded()) {
      continue;
    }
    const auto& r = it->second;
    e.kind = Io_kind::integer;
    e.has_range = true;
    e.range_min = r.min;
    e.range_max = r.max;
    e.is_signed = r.min < 0;
    e.bits = static_cast<int32_t>(std::max<int64_t>(1, upass::range_bits(*Dlop::create_integer(r.max), *Dlop::create_integer(r.min))));
  }
}

// A caller reads a typed output by its declared range. An output that `wrap`
// wrote may hold any value of its bits instead (`-> (r:Unsigned(max=4))` drives
// 0 to 7), so that is the range its port promises from here on.
void export_wrapped_output_ranges(Lnast& ln, const uPass_runner& runner) {
  for (auto& e : ln.io_meta().outputs) {
    if (e.kind != Io_kind::integer || e.array_size != 0 || !e.has_range || !runner.range_retracted(e.name)) {
      continue;
    }
    const auto bits = static_cast<uint32_t>(upass::range_bits(*Dlop::create_integer(e.range_max), *Dlop::create_integer(e.range_min)));
    const bool sign = e.range_min < 0;
    e.range_max = upass::max_from_bits(bits, sign).to_just_i64();
    e.range_min = upass::min_from_bits(bits, sign).to_just_i64();
  }
}

// User ruling 2026-09-28 (34): a `mod`/`pipe` input default that did not fold
// in the front end (a `comptime const`, a comb call, an if-expression, an
// attribute read of an input, a generic's expression) rode the body prologue
// as `store(__default_<in>, …)`. The unit's own walk folded it (a template's
// specialization once its generics are bound); its value replaces the
// `__default` io sentinel, the constant every caller drives an omitted port
// with (io_port::input_default_const, lnast.tolg). A default that does not
// fold, or does not fit the input's type, is an error here, once per unit.
void export_folded_input_defaults(Lnast& ln, const uPass_runner& runner) {
  const auto kind = ln.get_lambda_kind();
  if (ln.is_template() || (kind != "mod" && kind != "pipe")) {
    return;
  }
  const auto name = ln.get_top_module_name();
  auto bare = name.substr(name.rfind('.') == std::string_view::npos ? 0 : name.rfind('.') + 1);
  if (const auto mark = bare.find("__"); !ln.get_minters().empty() && mark != std::string_view::npos && mark > 0) {
    bare = bare.substr(0, mark);  // a specialization: the lambda as the user wrote it (`m`, not `m__u8_N_3`)
  }
  for (const auto& e : ln.io_meta().inputs) {
    if (!e.has_default) {
      continue;
    }
    const auto slot = upass::io_port::input_default_slot(&ln, e);
    if (slot.is_invalid() || !Lnast_ntype::is_const(ln.get_type(slot)) || ln.get_name(slot) != "__default") {
      continue;
    }
    const auto v = runner.comptime_value(Lnast_io_entry::default_value_name(e.name));
    if (!v) {
      // An extracted body can see the port type before its file's
      // imports publish their constant values. The kernel retries that
      // file and its specializations together on the next round.
      const auto& pending = uPass_constprop::pending_imports();
      if (std::ranges::any_of(pending, [&](const auto& p) {
            return name == p.unit || (name.starts_with(p.unit) && name.size() > p.unit.size() && name[p.unit.size()] == '.');
          })) {
        continue;
      }
      livehd::diag::err("pass.upass", "default-not-comptime", "type")
          .at(ln.span_of_nearest(slot))
          .msg("the default of input `{}` of `{}` is not a compile-time constant", e.name, bare)
          .hint(
              "a `mod`/`pipe` input default must fold to a compile-time constant: a literal, a generic, a `comptime "
              "const`, an attribute read, an enum entry, or a comb call or expression over them")
          .fatal();
    }
    std::optional<std::pair<Dlop, Dlop>> declared;  // (min, max)
    if (e.kind == Io_kind::integer && e.array_size == 0 && e.has_range) {
      declared = std::pair{*Dlop::create_integer(e.range_min), *Dlop::create_integer(e.range_max)};
    } else if (e.kind == Io_kind::integer && e.array_size == 0 && e.bits > 0) {
      const auto w = static_cast<uint32_t>(e.bits);
      declared = std::pair{upass::min_from_bits(w, e.is_signed), upass::max_from_bits(w, e.is_signed)};
    }
    if (declared && (v->lt_op(declared->first)->is_known_true() || v->gt_op(declared->second)->is_known_true())) {
      livehd::diag::err("pass.upass", "fcall-arg-overflow", "type")
          .at(ln.span_of_nearest(slot))
          .msg("the default of input `{}` of `{}` (value {}) does not fit its declared range [{}, {}]", e.name, bare, v->to_decimal_string(),
               declared->first.to_decimal_string(), declared->second.to_decimal_string())
          .hint("a default binds like an argument and never narrows implicitly: change the default, or widen the input's type")
          .fatal();
    }
    ln.set_name(slot, std::string(v->to_pyrope()));
  }
}
}  // namespace

void Pass_upass::setup() {
  Eprp_method m1("pass.upass", "lnast micropass (upass) controller", &Pass_upass::work);
  m1.add_label_optional("verifier", "enable lnast verifier upass", "true");
  m1.add_label_optional("constprop", "enable constant propagation upass", "true");
  m1.add_label_optional("coalescer",
                        "enable deferred-emit / DSE coalescer upass (auto = on, but parking self-disables on "
                        "verilog-origin units where DSE never fires)",
                        "auto");
  m1.add_label_optional("attributes", "enable Pyrope attribute upass (sticky propagation, comptime checks)", "true");
  m1.add_label_optional("bitwidth", "enable LNAST bitwidth range inference (publishes max/min for lnast_to_lgraph; see upass/upass.md §2)", "true");
  m1.add_label_optional("ssa",
                        "enable SSA normalisation: harvest I/O metadata into tree_io, expand I/O tuple nodes, "
                        "rename multi-assigned user variables to SSA-unique names",
                        "true");
  m1.add_label_optional("ssa_stream",
                        "fuse straight-line scalar SSA into the shared uPass runner for generated scalar LNASTs; "
                        "false forces the legacy pre-runner SSA tree rebuild (useful for differential checking)",
                        "true");
  m1.add_label_optional("assert", "enable assert test", "true");
  m1.add_label_optional("typecheck", "enable typecheck upass (kind/operator/nil checks; runs after attributes)", "true");
  m1.add_label_optional("semacheck",
                        "enable semacheck upass (semantic legality: read-only-attr writes, declare-once/shadowing; "
                        "the user-facing checks formerly in pass.lnastfmt)",
                        "true");
  m1.add_label_optional("tolg",
                        "lower each fully-specified function tree to an LGraph; leaves graphs on the pass var "
                        "for inou.cgen.verilog. Terminal step: runs after ssa+bitwidth. Default off.",
                        "false");
  m1.add_label_optional("toln",
                        "materialize the rewritten post-upass LNAST. toln:0 skips the whole staging build (emit_* "
                        "no-ops), the post-walk DCE, the coalescer, and the body swap when nothing downstream consumes "
                        "the LNAST (diagnostics-only runs, e.g. the LSP) — every pass still dispatches, so diagnostics "
                        "and io/bw side-channels are unchanged; forced back on while tolg:1 needs the rewritten tree. "
                        "Pair toln:0 with `--emit-dir pyrope:` to re-emit Pyrope from the original pre-upass "
                        "inou.slang/inou.prp LNAST. Default on.",
                        "true");
  m1.add_label_optional("dce",
                        "post-walk DCE mode: `rebuild` (default) materializes a cleaned staging tree; `mark` records "
                        "the dead statements on the Lnast for lnast.tolg to skip — no rebuild copy. The kernel sets "
                        "mark for lg-only flows (nothing downstream keeps the LNAST).",
                        "rebuild");
  m1.add_label_optional("preserve_param_provenance",
                        "keep a folded `pkg.PARAM` read SYMBOLIC in the materialized LNAST so `--emit-dir pyrope:` "
                        "re-emits the named constant instead of its value. lnast.tolg cannot wire a symbolic ref, so "
                        "the kernel only enables it for a pyrope-emitting, no-graphs compile (the pyrope counterpart "
                        "of the inou.slang flag of the same name). Default off.",
                        "false");
  m1.add_label_optional("reset_style",
                        "elaboration flag: sync|async reset wiring for implicit-reset flops (default sync — "
                        "target-dependent, FPGA-typical). A per-reg `:[sync=…]` attr beats the flag.",
                        "sync");
  m1.add_label_optional("order", "comma-separated upass names; overrides verifier/constprop/assert toggles (example: verifier,constprop,verifier)", "");
  m1.add_label_optional("inherit", "inherit labels from prior pipeline stages (default true); false resets sticky upass options", "true");
  m1.add_label_optional("verifier_pass", "verifier: expected count of comptime-known-true casserts (omit or -1 to disable check)", "");
  m1.add_label_optional("verifier_fail", "verifier: expected count of comptime-known-false casserts (omit or -1 to disable check)", "");
  m1.add_label_optional("verifier_include_funcs", "verifier: also tally casserts inside func_extract-spawned function bodies (default false)", "false");
  m1.add_label_optional("import_defer",
                        "surface unresolved live imports on the pass var (kernel iterate loop) instead of "
                        "hard-erroring (default false)",
                        "false");
  m1.add_label_optional("default_top", "INTERNAL instantiate this generic entry point with its declaration defaults", "");
  m1.add_label_optional("inline",
                        "true|false: inline fully-defined `comb` calls. Default FALSE — a directly-named comb is "
                        "emitted as a sub-module instance, preserving the comb boundary for debug/optimization; the "
                        "O2 compile recipe sets it true to flatten. (stateful `mod`/`pipe`, recursive, `ref`/var-arg, "
                        "and template combs always stay as instances/inline regardless.)",
                        "false");
  m1.add_label_optional("unroll", "INTERNAL true|false: benchmark source-loop expansion; seeded only by compile.unroll (default false)", "false");
  register_pass(m1);
}

Pass_upass::Pass_upass(const Eprp_var& var) : Pass("pass.upass", var) {
  inherit_labels = str_tools::option_is_true(var.get_stage("inherit", "true"));

  const auto get_label = [&](std::string_view label, std::string_view default_value = "") -> std::string_view {
    if (inherit_labels) {
      return var.get(label, default_value);
    }
    return var.get_stage(label, default_value);
  };

  auto order_txt = get_label("order");
  if (!order_txt.empty()) {
    upass_order = parse_order_csv(order_txt);
  }

  verifier_include_funcs = str_tools::option_is_true(get_label("verifier_include_funcs", "false"));

  // Per-pass config forwarded to the runner. Pick up labels whose meaning
  // is pass-specific (as opposed to runner/order labels above).
  auto capture_opt = [&](std::string_view label) {
    auto v = std::string(get_label(label, ""));
    if (!v.empty()) {
      pass_options[std::string(label)] = std::move(v);
    }
  };
  capture_opt("verifier_pass");
  capture_opt("verifier_fail");
  capture_opt("elaborate_test_ticks");
  capture_opt("keep_checks");  // keep an instance that nothing reads but that asserts (a simulation)
  capture_opt("coalescer");
  capture_opt("import_defer");
  capture_opt("inline");  // compile.upass.inline=false -> runner emits comb instances instead of inlining
  capture_opt("dce");     // dce:mark -> runner skips the post-DCE staging rebuild (lg-only flows)
  capture_opt("unroll");  // compile.unroll: one representation switch, false by default

  auto verifier_txt = get_label("verifier");
  bool do_verifier = verifier_txt != "false" && verifier_txt != "0";

  auto assert_txt = get_label("assert");
  bool do_assert = assert_txt != "false" && assert_txt != "0";

  auto constp_txt = get_label("constprop");
  bool do_constprop = constp_txt != "false" && constp_txt != "0";

  auto coalescer_txt = get_label("coalescer");
  bool do_coalescer = coalescer_txt != "false" && coalescer_txt != "0";

  auto attrs_txt = get_label("attributes");
  bool do_attrs = attrs_txt != "false" && attrs_txt != "0";

  auto bw_txt = get_label("bitwidth");
  bool do_bitwidth = bw_txt != "false" && bw_txt != "0";

  auto ssa_txt = get_label("ssa");
  bool do_ssa = ssa_txt != "false" && ssa_txt != "0";
  run_ssa = do_ssa;
  auto ssa_stream_txt = get_label("ssa_stream", "true");
  stream_ssa = ssa_stream_txt != "false" && ssa_stream_txt != "0";

  // tolg is a terminal LNAST->LGraph step, not part of the runner
  // order. Default off; enabled with tolg:1. Runs after the main walk so
  // ssa (io_meta) and bitwidth (bw_meta) have populated their side-channels.
  auto tolg_txt = get_label("tolg");
  run_tolg = tolg_txt != "false" && tolg_txt != "0";

  // toln gates materializing the rewritten LNAST (the staging→replace_body
  // swap after each tree's walk). toln:0 skips it for diagnostics-only runs
  // (the LSP passes tolg:0 toln:0); the tolg sub-pass reads the post-upass
  // tree, so tolg:1 forces the swap regardless. Default on.
  auto toln_txt = get_label("toln");
  run_toln = (toln_txt != "false" && toln_txt != "0") || run_tolg;

  // Named-constant provenance: a folded `pkg.PARAM` materializes as the
  // symbolic ref, for `--emit-dir pyrope:`. tolg cannot wire one, so refuse the
  // combination loudly instead of silently nil-wiring the design.
  auto prov_txt = get_label("preserve_param_provenance");
  preserve_param_provenance = prov_txt == "true" || prov_txt == "1";
  if (preserve_param_provenance && run_tolg) {
    livehd::diag::err("pass.upass", "provenance-needs-lnast", "unsupported")
        .msg("upass.preserve_param_provenance=true cannot be combined with tolg:1")
        .hint("symbolic pkg.PARAM refs do not lower to hardware; emit pyrope in a separate invocation")
        .emit();
    preserve_param_provenance = false;
  }

  // sync|async reset wiring for implicit-reset flops (tolg-only).
  reset_style = std::string(get_label("reset_style", "sync"));

  auto semacheck_txt = get_label("semacheck");
  bool do_semacheck = semacheck_txt != "false" && semacheck_txt != "0";

  auto typecheck_txt = get_label("typecheck");
  bool do_typecheck = typecheck_txt != "false" && typecheck_txt != "0";

  // An explicit dispatch order still needs structural option initialization:
  // lambda extraction always runs, and call binding consumes SSA I/O metadata.
  if (!upass_order.empty()) {
    return;
  }

  // Generalized warn-and-drop over the DECLARED pass dependency
  // edges (assert→constprop, typecheck→attributes, constprop→{attributes,
  // typecheck}, bitwidth→constprop, coalescer→{constprop,bitwidth}). The
  // runner's resolve_order silently pulls a declared dependency back in even
  // when its label disables it — honor the explicit disable instead: a
  // disabled pass drops its dependents (transitively), each with a warning.
  // An order=… csv spells the exact list and bypasses this.
  {
    // toln:0 && tolg:0 silently drops the coalescer first (nothing consumes
    // the rewritten LNAST — no warning for that policy drop).
    if (!run_toln) {
      do_coalescer = false;
    }
    struct Dep_edge {
      const char* pass;
      bool* flag;
      const char* dep;
      bool* dep_flag;
    };
    const Dep_edge edges[] = {
        {"typecheck", &do_typecheck, "attributes",     &do_attrs},
        {"constprop", &do_constprop, "attributes",     &do_attrs},
        {"constprop", &do_constprop,  "typecheck", &do_typecheck},
        { "bitwidth",  &do_bitwidth,  "constprop", &do_constprop},
        {"coalescer", &do_coalescer,  "constprop", &do_constprop},
        {"coalescer", &do_coalescer,   "bitwidth",  &do_bitwidth},
        {   "assert",    &do_assert,  "constprop", &do_constprop},
    };
    bool changed = true;
    while (changed) {
      changed = false;
      for (const auto& e : edges) {
        if (*e.flag && !*e.dep_flag) {
          livehd::diag::warn("pass.upass", "option-forced", "io").msg("{}:0 forces {}:0 ({} depends on {})", e.dep, e.pass, e.pass, e.dep).emit();
          *e.flag = false;
          changed = true;
        }
      }
    }
  }

  if (do_verifier) {  // 1st and last pass
    upass_order.emplace_back("verifier");
  }

  // semacheck runs first among the semantic passes: its checks
  // (read-only-attr writes, declare-once/shadowing) want the tree closest to
  // user source and fail fast before the value passes do work. It is a
  // one-shot begin_iteration walk, so its slot in the per-node dispatch order
  // is irrelevant — only that it is registered before the walk starts.
  if (do_semacheck) {
    upass_order.emplace_back("semacheck");
  }

  // Phase 1 of the attribute pass runs before constprop so sticky/attribute
  // state is available when constprop folds `.[attr]` reads (Phase 2 in
  // attribute_todo.md). Later phases of attributes hook in after constprop;
  // they share the same `attributes` plugin and are toggled internally.
  if (do_attrs) {
    upass_order.emplace_back("attributes");
  }

  // typecheck (kind-only) runs after attributes (declared kinds available) and
  // before constprop (sees original ops + dead branches; fails fast on a type
  // error before the value passes do work).
  if (do_typecheck) {
    upass_order.emplace_back("typecheck");
  }

  // With no consumer of the rewritten LNAST (toln:0 && tolg:0 — run_toln
  // already folds tolg in), the coalescer has nothing to do: it is pure
  // deferred-emit / dead-store elimination with zero diagnostics, and the
  // tree it shapes is never materialized. Drop it from the default order
  // (an explicit order=… csv is honored untouched).
  if (!run_toln) {
    do_coalescer = false;
  }

  if (do_constprop) {
    upass_order.emplace_back("constprop");
  }
  // Bitwidth is the LAST opt pass in the single runner walk: it has
  // no fold_ref (decoupled from the iterative const-fold), is read-only (votes
  // keep), observes every store PRE-DCE so it can capture overflow even on dead
  // comptime consts, and publishes max/min into bw_meta at end_run for the
  // future lnast_to_lgraph. See upass/upass.md §2 "bitwidth".
  if (do_bitwidth) {
    upass_order.emplace_back("bitwidth");
  }
  // Coalescer runs after constprop so its handle_op sees an up-to-date
  // runner_fold_fn — the known-const guard skips parking when constprop has
  // already proven the LHS comptime, letting constprop's classify drop fire.
  if (do_coalescer) {
    upass_order.emplace_back("coalescer");
  }
  if (do_assert) {  // last before codegen
    upass_order.emplace_back("assert");
  }

  if (do_verifier) {  // 1st and last pass
    upass_order.emplace_back("verifier");
  }

  if (upass_order.empty()) {
    fail_upass_runtime("no-pass-enabled", "io", "pass.upass has every sub-pass disabled: nothing left to run");
  }
}

void Pass_upass::work(Eprp_var& var) {
  Pass_upass up(var);

  LHD_LOG("upass", info, "run: {} input unit(s), {} pass(es) in order", var.lnasts.size(), up.upass_order.size());

  // Test-level expectations (verifier_pass / verifier_fail) describe the
  // whole program, including any helper lnasts func_extract spawns from
  // comb func_defs. Counts are aggregated across every verifier instance
  // and checked once via uPass_verifier::finalize_aggregate after the
  // last lnast has been processed.
  uPass_verifier::reset_aggregate();
  uPass_verifier::set_aggregate_expected(parse_expected_count(up.pass_options, "verifier_pass"), parse_expected_count(up.pass_options, "verifier_fail"));

  // Fresh unresolved-import slate for this invocation.
  uPass_constprop::reset_pending_imports();
  var.unresolved_imports.clear();

  // A unit/tree name present in more than one input is ambiguous
  // when imported. The registry is name-keyed (last-wins), so detect the
  // duplicates up front from var.lnasts (loaded ln: units + this invocation's
  // sources) and hand the set to constprop, which errors only if an `import`
  // actually resolves to one (non-imported collisions stay tolerated).
  {
    absl::flat_hash_map<std::string, int> name_count;  // case-sensitive: Module_Fo and MODULE_FO are distinct
    for (const auto& ln : var.lnasts) {
      // A TEMPLATE does not count as a provider of its name: an IDENTITY
      // specialization minted by the runner (every generic at its declared
      // default) is named after the template and lives alongside it, and that
      // pair is one unit, not an ambiguous import.
      if (ln->is_template()) {
        continue;
      }
      ++name_count[std::string(ln->get_top_module_name())];
    }
    absl::flat_hash_set<std::string> ambiguous;
    for (const auto& [name, n] : name_count) {
      if (n > 1) {
        ambiguous.insert(name);
      }
    }
    uPass_constprop::set_ambiguous_units(std::move(ambiguous));
  }

  // Capture the entry-point count before lambda splitting so the extraction
  // loop does not revisit trees it appends. Track those spawned trees by
  // identity below: an incremental order restoration may move them away from
  // the tail before the runner reaches them.
  const auto original_lnast_count = var.lnasts.size();
  absl::flat_hash_set<const Lnast*> function_bodies;

  // prp2lnast already streams named lambdas into their final per-function
  // trees.  Publish those siblings before the compatibility extractor scans
  // the source wrappers.  The extractor remains for non-Pyrope producers and
  // old/restored trees that still contain real func_def bodies.
  for (std::size_t idx = 0; idx < original_lnast_count; ++idx) {
    for (auto& fn : var.lnasts[idx]->take_streamed_lambdas()) {
      function_bodies.insert(fn.get());
      var.add(std::move(fn));
    }
  }
  const auto split_lnast_count = var.lnasts.size();

  // ── Front-end lambda split (2g). Pull every comb/pipe/mod func_def out of
  // each entry-point tree into its own `top -> [io, stmts]` Lnast and drop it
  // from the module body, so the main walk + tolg never see func_defs. This is
  // a direct, materialize-free tree surgery replacing the old runner-based
  // func_extract pass: a no-op on function-free inputs (where the old pass
  // re-materialized the whole module tree regardless — the dominant cost), and
  // it never rebuilds a tree that dropped nothing. Iterate by index up to the
  // ORIGINAL count: the appended trees already arrive in extracted unit form
  // and carry no func_def to split. SSA below harvests io_meta from them.
  for (std::size_t idx = 0; idx < split_lnast_count; ++idx) {
    const auto ln = var.lnasts.at(idx);
    if (ln->is_pre_elaborated() || ln->is_upass_converged() || function_bodies.contains(ln.get())) {
      continue;  // already detupled + lambda-split (loaded import / earlier round)
    }
    LHD_BENCH("pass", "upass.lambda_split", std::string(ln->get_top_module_name()));
    // Excerpt provider for any diagnostic emitted while this unit is split.
    livehd::diag::Locator_scope diag_scope(&ln->source_locator());
    for (const auto& new_ln : upass::extract_lambda_functions(ln)) {
      function_bodies.insert(new_ln.get());
      var.add(new_ln);
    }
  }

  // A mixed incremental restore has cached function trees already present,
  // while functions owned by dirty files are created by the loop above. Put
  // the complete forest back in the recorded cold order only now, after every
  // missing function has been extracted. Persisted LN directories sort by
  // name, so their on-disk order is not an execution-order substitute.
  if (!var.lnast_order_hint.empty()) {
    // Name -> queue, not name -> tree: duplicate top-module names are tolerated
    // upstream (non-imported collisions), and a single-slot map would silently
    // drop every tree after the first per name from the forest.
    absl::flat_hash_map<std::string, std::deque<std::shared_ptr<Lnast>>> by_name;
    for (const auto& ln : var.lnasts) {
      by_name[std::string(ln->get_top_module_name())].push_back(ln);
    }
    auto take = [&](const std::string& name) -> std::shared_ptr<Lnast> {
      auto it = by_name.find(name);
      if (it == by_name.end() || it->second.empty()) {
        return {};
      }
      auto ln = std::move(it->second.front());
      it->second.pop_front();
      if (it->second.empty()) {
        by_name.erase(it);
      }
      return ln;
    };
    std::vector<std::shared_ptr<Lnast>> ordered;
    ordered.reserve(var.lnasts.size());
    for (const auto& name : var.lnast_order_hint) {
      if (auto ln = take(name)) {
        ordered.push_back(std::move(ln));
      }
    }
    for (const auto& ln : var.lnasts) {
      if (auto rest = take(std::string(ln->get_top_module_name()))) {
        ordered.push_back(std::move(rest));
      }
    }
    var.lnasts = std::move(ordered);
  }

  // User ruling 2026-09-28 (28): the untyped output of a fully typed `mod`/
  // `pipe` carries the range its body derives (the callee's bw_meta), and a
  // caller's walk checks the call site against it -- so walk each such callee
  // before its callers, whatever the declaration order. Other callees keep
  // their queue order (a comb is inlined from whichever body is registered).
  var.lnasts = uPass_tolg::lowering_order(var.lnasts, [](const Lnast& callee) {
    const auto kind = callee.get_lambda_kind();
    return !callee.is_template() && (kind == "mod" || kind == "pipe");
  });

  if (up.upass_order.empty()) {
    uPass_verifier::finalize_aggregate();
    return;
  }

  // ── SSA normalisation (ssa:1): run after the lambda split, before the main
  // runner.  Harvests I/O metadata into lnast->io_meta(), expands I/O
  // tuple_add nodes into a flat stmts body, drops the top-level 'io' node.
  // Only function-body LNASTs (the ones the split spawned) have the
  // io+stmts layout; run() is a no-op on top-level LNASTs.
  if (up.run_ssa) {
    for (const auto& ln : var.lnasts) {
      if (ln->is_pre_elaborated() || ln->is_upass_converged()) {
        continue;  // body already SSA'd (ln: manifest io_meta / earlier round)
      }
      LHD_BENCH("pass", "upass.ssa", std::string(ln->get_top_module_name()));
      uPass_ssa::run(ln, &var.lnasts, up.stream_ssa);
    }
  }

  Constprop_registry_scope constprop_registry_scope(var.lnasts);

  // Shared comb-call-inliner registry, built ONCE and reused by every per-unit
  // runner below. ensure() walks each lnast body exactly once across the whole
  // pass; calling it per iteration is an O(1) no-op unless a runner appended new
  // lnasts (template specializations), which it then folds in incrementally.
  // (The old code rebuilt this from scratch inside every runner, re-walking
  // every lnast's whole tree per unit — O(units^2 * tree), the XSCore "hang".)
  uPass_function_registry function_registry;
  if (const auto it = up.pass_options.find("keep_checks"); it != up.pass_options.end()) {
    function_registry.keep_checks = str_tools::option_is_true(it->second);
  }
  // Semantic tuple layouts are learned by the file-level runner and reused by
  // the extracted function runners that follow it. This is deliberately a
  // compact symbol-table side registry, never another LNAST/tree pass.
  // A converged file wrapper will not run again to publish its declarations.
  if (!var.pyrope_type_layouts || std::ranges::none_of(var.lnasts, [](const auto& ln) { return ln->is_upass_converged(); })) {
    var.pyrope_type_layouts = std::make_shared<uPass_detuple_registry>();
  }
  auto& detuple_registry = *var.pyrope_type_layouts;

  // Module names already in the queue, for O(1) dedup of runner-spawned
  // specializations below (was an O(lnasts) linear scan per spawn — O(M^2) on a
  // specialization-heavy design). Seeded from the current queue (entry points +
  // the pre-walk lambda split); kept in sync on every var.add inside the loop.
  // A TEMPLATE's name is deliberately NOT seeded: a runner-minted IDENTITY
  // specialization (every generic at its declaration default, no port type
  // injected) is named after the template itself, so seeding it would make the
  // dedup below DROP the only tree that can actually lower — the template mints
  // no GraphIO (upass_tolg::register_io) and the call would then bind nothing.
  // The top-specialization below re-inserts its own name for the same reason.
  // Each name maps to the queued tree that holds it, so a deduplicated re-mint
  // can still record its minter on the kept specialization.
  absl::flat_hash_map<std::string, Lnast*> seen_module_names;
  for (const auto& ln : var.lnasts) {
    if (ln && !ln->is_template()) {
      seen_module_names.try_emplace(std::string(ln->get_top_module_name()), ln.get());
    }
  }

  // The tree aegraph's per-unit stats, summarized once after the queue below.
  upass::Staging_rewrite_stats aeg_total;

  // Walk as a queue: structural passes can append new LNASTs (e.g. extracted
  // comb functions), and those generated trees should run through the same
  // configured upass pipeline before downstream stages see them.
  for (std::size_t idx = 0; idx < var.lnasts.size(); ++idx) {
    auto ln = var.lnasts.at(idx);
    function_registry.ensure(var.lnasts);  // folds in any newly-appended lnasts
    // Skip when an IDENTITY specialization of this template already sits in the
    // queue under the template's own name: a call site minted it (typically in
    // the kernel's EARLIER pass.upass round -- the default-top round runs last,
    // after imports converge), and that unit IS the defaulted top. Specializing
    // again mints a SECOND unit with the same name; tolg then lowers both into
    // one GraphIO, the second lowering deletes the first graph, and every holder
    // of the first handle (lowered / Eprp_var::graphs) walks released storage.
    if (ln->is_template() && ln->get_top_module_name() == var.get("default_top") && !seen_module_names.contains(std::string(ln->get_top_module_name()))) {
      auto manager = std::make_shared<upass::Lnast_manager>(ln);
      uPass_runner specializer(manager, {}, up.pass_options);
      specializer.set_function_registry(function_registry);
      specializer.set_detuple_registry(detuple_registry);
      ln = specializer.specialize_top_defaults();
      var.lnasts[idx] = ln;
      // Minted by the design itself (minter ""), not by a call site, and it
      // REPLACED its template: the compile cache must not restore this unit
      // around a dirty caller, which may need the template to mint another
      // specialization.
      ln->add_minter("");
      // The specialized top REPLACES the template in-place under the same name;
      // record it so a call site that also identity-specializes this module does
      // not append a second, duplicate unit with that name.
      seen_module_names.try_emplace(std::string(ln->get_top_module_name()), ln.get());
      if (up.run_ssa) {
        uPass_ssa::run(ln, &var.lnasts, up.stream_ssa);
      }
    }
    // A pre-elaborated import is reused as-is: it stays REGISTERED above (so
    // callers resolve it through its restored io_meta) and is lowered by the
    // tolg step below, but its body is NOT re-walked — re-running constprop/
    // runner on an already-elaborated tree is the dominant redundant cost and
    // re-versions its private `___ssa_` names.
    if (ln->is_pre_elaborated()) {
      continue;
    }

    // Same for a unit that CONVERGED in an earlier round of the kernel's
    // import_defer loop: a later round runs only because some other unit is
    // still blocked, and re-walking an already-elaborated body is not just
    // redundant — SSA would demote its private `___ssa_N` names into the
    // `__wN` namespace the generated source already uses, aliasing two
    // distinct variables, after which constprop folds live logic to a
    // constant and DCE deletes the real cone.
    if (ln->is_upass_converged()) {
      continue;
    }

    // A `<unit>.__pub` wrapper is a synthetic, durable pub INDEX loaded from an
    // `ln:` dir — the importer reads its `store(pub, value)` / attr_set leaves
    // to bind an `import("unit")` namespace (upass.call_resolver). It is data,
    // not a compilable unit: walking it here folds each file-scope pub `store`
    // into the symbol table and, since nothing in the wrapper READS the name,
    // the fold does not re-emit it, so replace_body() below leaves the wrapper
    // EMPTY. A later `import("unit")` then binds an empty namespace and every
    // `unit.CONST` reads nil. Leave the wrapper's body intact for the reader;
    // it is already excluded from tolg. (This is why a package's `pub const`
    // was lost across `ln:` reuse — the value survived on disk and at load, and
    // was gutted here.)
    if (ln->get_top_module_name().ends_with(".__pub")) {
      continue;
    }

    LHD_BENCH("pass", "upass.runner", std::string(ln->get_top_module_name()));
    // Excerpt provider: diagnostics emitted while this unit is walked render
    // their caret excerpt through the unit's locator (hash-validated bytes).
    livehd::diag::Locator_scope diag_scope(&ln->source_locator());

    // A not-fully-typed template (var-args / untyped params) is
    // realized ONLY at call sites (comb inline / pipe-mod specialize), never as a
    // standalone unit. Run its walk NON-materializing so its diagnostics +
    // comptime casserts still fire (paths_if's `verifier_include_funcs` body),
    // but its body is never rewritten — materializing it would try to unroll a
    // `for` over unbound var-args, corrupt the body (drop the post-loop output
    // write), and flip it non-inlinable for real callers. Its standalone
    // specializations are likewise spurious (real ones happen at call sites), so
    // its take_new_lnasts() is dropped. tolg/timecheck/pipe also skip templates.
    const bool is_template = ln->is_template();
    auto lm = std::make_shared<upass::Lnast_manager>(ln);

    // For func_extract-spawned lnasts, strip the verifier unless the test opted in
    // via verifier_include_funcs:true — dropping the verifier here avoids
    // double-walking unproven function bodies into the aggregate.
    auto order = up.upass_order;
    const bool is_function_body = function_bodies.contains(ln.get()) || !ln->get_lambda_kind().empty();
    if (is_function_body && !up.verifier_include_funcs) {
      order.erase(std::remove(order.begin(), order.end(), "verifier"), order.end());
    }
    // In auto mode the coalescer disables itself for generated SSA trees
    // (Verilog-read, or Pyrope regenerated from Verilog: `::[timecheck=false]`).
    // Remove it before constructing the runner as well: leaving the disabled
    // plugin in the dispatch vector still made every generated operation pay a
    // virtual call (millions per large module). An explicit coalescer setting
    // continues to win and keeps the plugin in the requested order.
    // The "auto" test must match uPass_coalescer::set_options, which lowercases
    // the value before comparing — otherwise `coalescer=AUTO` reads as explicit
    // here and as auto there.
    const auto coalescer_opt = up.pass_options.find("coalescer");
    bool coalescer_auto = coalescer_opt == up.pass_options.end();
    if (!coalescer_auto) {
      coalescer_auto = str_tools::ascii_fold(coalescer_opt->second) == "auto";
    }
    if (ln->is_timecheck_off() && coalescer_auto) {
      order.erase(std::remove(order.begin(), order.end(), "coalescer"), order.end());
    }
    // A register is read before it is written, so a late `wrap` can break a
    // declared range the walk already used. The walk then starts over, told so.
    const auto entry_ranges = ln->bw_meta();
    std::unique_ptr<uPass_runner> walk;
    do {
      auto next = std::make_unique<uPass_runner>(lm, order, up.pass_options);
      // toln:0 && tolg:0: nothing consumes the rewritten LNAST, so skip building
      // the staging tree (emit_* no-ops) and the post-walk DCE entirely — the
      // walk still dispatches every pass, so diagnostics and side-channels
      // (io_meta/bw_meta) are unchanged. The func_extract pre-loop above keeps
      // materializing (the main walk consumes its rewrite).
      next->set_materialize(up.run_toln && !is_template);  // never rewrite a template body
      next->set_preserve_param_provenance(up.preserve_param_provenance);
      next->set_is_function_body(is_function_body);
      next->set_function_registry(function_registry);  // 1i: comb bodies to inline from (shared, built once)
      next->set_detuple_registry(detuple_registry);
      next->set_staging_rewrite(&upass::aeg::rewrite_staging);  // the tree aegraph: no switch, gated by the runner
      if (next->has_configuration_error()) {
        fail_upass_runtime("bad-configuration", "io", std::format("pass.upass invalid pass configuration: {}", next->get_configuration_error()));
      }
      if (walk) {
        next->learn_retracted_ranges(*walk);
        ln->bw_meta() = entry_ranges;
      }
      next->run();
      walk = std::move(next);
      lm = std::make_shared<upass::Lnast_manager>(ln);
    } while (walk->must_restart());
    auto& runner = *walk;
    aeg_total += runner.staging_rewrite_stats();

    // Swap the rewritten staging tree into the existing Lnast so downstream
    // passes (lnast.dump, …) see the folded/DCE'd IR. Slot identity (the
    // shared_ptr in var.lnasts and the underlying TreeIO Tid) is preserved.
    // toln:0 (diagnostics-only runs, e.g. the LSP) skips the swap — nothing
    // downstream reads the rewritten tree, so the original body stays put and
    // the staging rebuild is dropped. run_toln is forced on while tolg:1 (the
    // tolg sub-pass below reads the post-upass tree).
    if (up.run_toln && !is_template) {
      auto staged = runner.take_staging();
      if (staged) {
        ln->replace_body(staged);  // adopts staged's name pool with the body
        // After replace_body (which drops any older copy): a comb's private
        // lowering body, which only its own tolg build reads.
        if (auto low = runner.take_lowering_staging()) {
          ln->set_lowering_body(*low);
        }
      }
    }
    if (is_template) {
      continue;  // drop a template's standalone staging + spurious specializations
    }
    export_derived_output_ranges(*ln, runner);
    export_wrapped_output_ranges(*ln, runner);
    export_folded_input_defaults(*ln, runner);
    auto new_lnasts = runner.take_new_lnasts();
    for (const auto& new_ln : new_lnasts) {
      // A runner-spawned tree (a specialized pipe/mod/fluid template
      // clone) is appended AFTER the pre-walk SSA loop, so SSA must run on it
      // here to populate io_meta before the queue walk reaches it
      // (typecheck/bitwidth/pipe/tolg all read io_meta). Dedup by module name:
      // an identical signature minted from another call site (any tree) yields
      // the same mangled name — keep the first, the call resolves to it. O(1)
      // membership test (insert.second is false when the name is already queued).
      // Every minter is recorded, the deduplicated ones included: the compile
      // cache keeps a restored specialization only while one of them is kept.
      const auto [seen, fresh] = seen_module_names.try_emplace(std::string(new_ln->get_top_module_name()), new_ln.get());
      if (!fresh) {
        // A provisionally restored identity clone has no surviving minter
        // until a live call requests that exact specialization again.
        if (seen->second != nullptr && (!seen->second->get_minters().empty() || seen->second->is_graph_restored())) {
          seen->second->add_minter(ln->get_top_module_name());
        }
        continue;
      }
      new_ln->add_minter(ln->get_top_module_name());
      if (up.run_ssa) {
        uPass_ssa::run(new_ln, &var.lnasts, up.stream_ssa);
      }
      function_bodies.insert(new_ln.get());
      var.add(new_ln);
    }
  }

  upass::aeg::report(aeg_total);

  // ── LNAST timecheck discharge. Verifies + marks-checked every
  // statically-derivable `@[N]` obligation (and the mod declared-output /
  // pipe sigma<=min checks) with located diagnostics. Runs BEFORE uPass_pipe
  // so a pipe body's sigma excludes the inserted output flop, and UNGATED by
  // toln so the LSP pipeline gets the errors too. Whatever stays underived
  // lowers into the LG pending checks.
  for (const auto& ln : var.lnasts) {
    if (ln->is_template() || ln->is_pre_elaborated() || ln->is_upass_converged()) {
      continue;  // template: no timing yet; pre-elaborated/converged: already timecheck'd
    }
    uPass_timecheck::run(ln, var.lnasts);
  }

  // ── LN pipe upass. Inserts the per-output pipeline flop —
  // declare(reg)+stages plus the din/q rebind stores — into every `pipe`
  // function tree (io_meta outputs with stages_min >= 1; comb trees no-op).
  // Runs AFTER the main walk so constprop never folds the reg loop away,
  // and BEFORE the terminal consumers so both see the inserted reg: tolg
  // below, and the future lnast_to_slop. toln:0 (diagnostics-only, e.g. the
  // LSP) skips it along with everything else that shapes the output tree.
  if (up.run_toln) {
    for (const auto& ln : var.lnasts) {
      if (ln->is_template() || ln->is_pre_elaborated() || ln->is_upass_converged()) {
        continue;  // template: specialize first; pre-elaborated/converged: output
                   // flop is already in the post-pipe body (re-running doubles it)
      }
      uPass_pipe::run(ln);
    }
  }

  if (function_registry.keep_checks) {
    function_registry.ensure(var.lnasts);
    for (const auto& ln : var.lnasts) {
      ln->set_asserts(function_registry.checking_callees.contains(ln->get_top_module_name()));
    }
  }

  // ── Terminal LNAST->LGraph lowering (tolg:1). Runs last, after
  // ssa populated io_meta() and bitwidth populated bw_meta() for every lnast.
  // Each fully-specified function tree becomes one hhds::Graph pushed onto the
  // pass var so a downstream inou.cgen.verilog stage can emit it.
  // Two-phase: register every module's GraphIO first so call
  // sites can bind callee GraphIOs (Sub instances) regardless of build order.
  if (up.run_tolg) {
    // reject two units pinned to the same artifact name before any
    // GraphIO is created (shared helper; see upass_tolg).
    uPass_tolg::detect_lg_collisions(var.lnasts);
    for (const auto& ln : var.lnasts) {
      uPass_tolg::register_io(ln, "lgdb_tolg", var.lnasts);
    }
    std::vector<std::shared_ptr<hhds::Graph>> lowered;
    // Callees lower first, so a caller's combinational-loop checks read its
    // children's finished bodies (the order lhd's lower_lnasts uses).
    for (const auto& ln : uPass_tolg::lowering_order(var.lnasts)) {
      auto g = uPass_tolg::run(ln, "lgdb_tolg", var.lnasts, up.reset_style);
      if (g) {
        // Same rule as lhd's lower_lnasts: tolg replaces a same-named body and
        // tombstones the older handle, which must not stay in either list.
        const auto replaced = [&g](const std::shared_ptr<hhds::Graph>& old) { return old && old != g && old->get_name() == g->get_name(); };
        std::erase_if(var.graphs, replaced);
        std::erase_if(lowered, replaced);
        var.add(g);
        lowered.push_back(g);
      }
    }
    uPass_tolg::gate_activation_clocks(lowered);
  }

  // ── Unresolved live imports. With import_defer:1 the kernel's
  // iterate loop consumes them via var.unresolved_imports (whole-file retry
  // once the exporter publishes); standalone, they are hard errors listing
  // the import string and the searched inputs.
  if (const auto& pend = uPass_constprop::pending_imports(); !pend.empty()) {
    const auto defer_txt = [&]() -> std::string {
      auto it = up.pass_options.find("import_defer");
      return it != up.pass_options.end() ? it->second : "";
    }();
    const bool defer = !(defer_txt.empty() || defer_txt == "0" || defer_txt == "false");
    if (defer) {
      for (const auto& p : pend) {
        var.unresolved_imports.emplace_back(p.unit, p.text);
      }
      // Deferred round: blocked files retry wholesale next round, so the
      // verifier tallies of this round are partial — don't enforce the
      // expected counts (the converged round does).
      return;
    } else {
      std::set<std::pair<std::string, std::string>> seen;
      std::string searched;
      for (const auto& ln : var.lnasts) {
        const auto name = std::string(ln->get_top_module_name());
        if (name.find('.') != std::string::npos) {
          continue;  // derived trees — list file-level units only
        }
        if (!searched.empty()) {
          searched += ", ";
        }
        searched += name;
      }
      for (const auto& p : pend) {
        if (!seen.emplace(p.unit, p.text).second) {
          continue;
        }
        livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                           .code = "import-unresolved",
                                                           .category = "name",
                                                           .pass = "pass.upass",
                                                           .message = std::format("unit `{}`: unresolved import \"{}\"", p.unit, p.text),
                                                           .hint = std::format("searched inputs: {}", searched.empty() ? "(none)" : searched)});
      }
      abort_upass_runtime(std::format("{} unresolved import(s)", seen.size()));
    }
  }

  uPass_verifier::finalize_aggregate();
}
