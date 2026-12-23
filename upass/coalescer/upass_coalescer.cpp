// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "upass_coalescer.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include "debug_env.hpp"
#include "lnast.hpp"
#include "lnast_ntype.hpp"
#include "str_tools.hpp"

// Registered once here (not in the header) to avoid duplicate-registration
// errors when multiple TUs include upass_coalescer.hpp.
static upass::uPass_plugin plugin_coalescer("coalescer", upass::uPass_wrapper<uPass_coalescer>::get_upass, {"constprop", "bitwidth"});

void uPass_coalescer::set_options(const upass::Options_map& opts) {
  auto it = opts.find("coalescer");
  if (it == opts.end()) {
    return;
  }
  // "auto" (the pass.upass label DEFAULT — every runner gets the label, so a
  // key-present check cannot tell "user said 1" from "nobody said anything")
  // keeps the begin_iteration verilog-origin self-disable armed; an explicit
  // 0/1 pins the behavior.
  if (str_tools::ascii_fold(it->second) == "auto") {
    return;
  }
  enabled = str_tools::option_is_true(it->second);
  enabled_forced = true;
}

void uPass_coalescer::begin_iteration() {
  boundary_names_.clear();
  if (const auto& ln = lm->get_lnast(); ln) {
    for (const auto& e : ln->io_meta().inputs) {
      boundary_names_.insert(e.name);
    }
    for (const auto& e : ln->io_meta().outputs) {
      boundary_names_.insert(e.name);
    }
  }
  if (const auto& ln = lm->get_lnast(); ln && ln->needs_stream_ssa()) {
    // Streaming SSA assigns output names at the source statement's original
    // position. Parking that statement and replaying it after later writes
    // would make its RHS observe a newer version. Generated SSA-shaped units
    // have only declaration/poison overwrites here, so coalescing has no useful
    // DSE opportunity anyway.
    enabled = false;
    repeat_names_.clear();
    return;
  }
  // Only a name written MORE THAN ONCE can be dead-store-eliminated, so parking
  // a write-once name is pure overhead (measured 3,147,133 parks -> 8 DSE drops
  // on XiangShan's Rob.Rob, 70s of an 80s walk = 87%). Pre-scan the unit and
  // park only repeat-writes. Origin-AGNOSTIC: an SSA/firtool-shaped Verilog
  // import AND an SSA-shaped hand-written Pyrope both skip the cost, while the
  // `mut a=1; a+=1; a+=1` accumulator (a written N times) still coalesces. This
  // replaces the former `is_verilog_origin` default-off, which was a proxy for
  // "SSA-shaped" that mis-charged SSA-shaped Pyrope and needed the `::[hdl]`
  // origin bit. An explicit `coalescer:0/1` (enabled_forced) still wins.
  if (enabled_forced) {
    if (enabled) {
      prescan_repeat_writes();
    }
    return;
  }

  const auto& ln = lm->get_lnast();
  if (ln && ln->is_timecheck_off()) {
    // Slang's flattened SSA form has many names repeated across mutually
    // exclusive scopes, but almost no two writes that this boundary-flushing
    // pass can actually coalesce. The full-unit repeat-name pre-scan therefore
    // over-approximates heavily and turns into pure park/flush work. Pyrope
    // re-emitted from Verilog carries `::[timecheck=false]`, so keying on it
    // gives the round trip the same fast path. Semantics-neutral: skipping
    // this dead-store elimination never changes the result.
    enabled = false;
    repeat_names_.clear();
    return;
  }
  prescan_repeat_writes();
}

void uPass_coalescer::prescan_repeat_writes() {
  repeat_names_.clear();
  const auto& ln = lm->get_lnast();
  if (!ln) {
    return;
  }
  // A name is a write target when it is a node's FIRST child ref (op/assign/
  // store LHS). We also count a few reads (e.g. an `if` cond ref) — a harmless
  // OVER-count (adds at most some extra parking); we never UNDER-count, so a
  // genuine repeat-write is never missed (missing one would silently drop a
  // real DSE). Iterative walk to avoid deep recursion on large units.
  absl::flat_hash_map<std::string_view, int> cnt;
  std::vector<Lnast_nid> stack{ln->get_root()};
  while (!stack.empty()) {
    const Lnast_nid nid = stack.back();
    stack.pop_back();
    const auto type = ln->get_type(nid);
    // IO entries and declarations introduce names; they are not value writes.
    // Counting them made every single assignment to a declared/port name look
    // repeated, defeating the write-once fast path. Do not descend into the IO
    // signature either: its tuple stores describe the ABI, not body drivers.
    if (Lnast_ntype::is_io(type)) {
      continue;
    }
    const Lnast_nid c0 = ln->get_first_child(nid);
    if (!Lnast_ntype::is_declare(type) && !c0.is_invalid() && Lnast_ntype::is_ref(ln->get_type(c0))) {
      ++cnt[ln->get_name(c0)];
    }
    for (const auto& c : ln->children(nid)) {
      stack.push_back(c);
    }
  }
  for (const auto& [n, c] : cnt) {
    if (c >= 2) {
      repeat_names_.insert(std::string(n));
    }
  }
}

void uPass_coalescer::process_declare() {
  // declare(ref(var), TYPE, const(mode), [value]). Record `mut`-declared names
  // (mode const at child 2). Mirrors uPass_constprop::process_declare. The
  // cursor is restored by the runner's dispatch_to_passes, but be tidy here too.
  const auto here = lm->save_cursor();
  if (move_to_child() && is_type(Lnast_ntype::Lnast_ntype_ref)) {
    auto var = std::string(current_text());
    if (move_to_sibling() && move_to_sibling() && is_type(Lnast_ntype::Lnast_ntype_const)) {
      auto mode = current_text();
      if (mode == "mut" || mode.starts_with("mut ")) {
        mut_decl_names.insert(std::move(var));
      }
    }
  }
  lm->restore_cursor(here);
}

bool uPass_coalescer::is_comptime(std::string_view name) const {
  if (runner_st == nullptr) {
    return false;
  }
  auto folded = runner_st->known_const_scalar(name);
  return folded && !folded->is_invalid() && !folded->has_unknowns();
}

void uPass_coalescer::handle_op() {
  if (!enabled) {
    return;
  }

  std::string lhs_text;
  bool lhs_is_ref = false;

  // Walk children. Child 0 is the LHS (a ref). Subsequent children are
  // operands; each `ref` operand is a read of that name and triggers a
  // pending flush.
  bool got = move_to_child();
  if (got) {
    lhs_is_ref = is_type(Lnast_ntype::Lnast_ntype_ref);
    if (lhs_is_ref) {
      lhs_text = std::string{current_text()};
    }
  } else {
    return;
  }

  bool reads_mutable = false;
  while (move_to_sibling()) {
    if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      auto ref_text = current_text();
      std::string_view key = strip_io_prefix(ref_text);
      if (key != strip_io_prefix(lhs_text) && repeat_names_.contains(key)) {
        reads_mutable = true;
      }
      // Fast path: most refs have no pending entry — probe by string_view
      // (absl's transparent hashing skips the std::string allocation).
      // Avoids one allocation per ref read on the bulk-arithmetic loop.
      auto p = pending.find(ref_text);
      if (p == pending.end() && key != ref_text) {
        p = pending.find(key);
      }
      if (p != pending.end()) {
        // Copy the key out before flush_one erases the slot — flush_one
        // takes by std::string& and we want a stable name to pass.
        std::string name = p->first;
        // A comptime-known read is served by fold_ref at the consumer — the
        // parked store need not be materialized for this read to be correct.
        // Skipping the flush lets a later write to the same name supersede
        // (DSE) the parked store. This is what makes `mut a=1; a+=1; a+=1`
        // collapse: each `a+=1` lowers to `plus(_, a, 1)` which READS `a`;
        // without this gate the read flushes the pending store every time, so
        // no store is ever superseded. A genuine runtime read still flushes.
        if (!is_comptime(name)) {
          flush_one(name);
        }
      }
    }
  }
  move_to_parent();

  // Self-read tracking: whether any ref operand in RHS reads the LHS name.
  // A self-read forces flush of the prior pending (so the RHS sees the
  // correct value); after the flush, parking the new stmt is still legal
  // because the new stmt has its own materialized RHS.
  std::string lhs_strip{strip_io_prefix(lhs_text)};

  if (!lhs_is_ref || lhs_text.empty()) {
    return;
  }

  // Boundary signals carry timing & boundary semantics — never park; let the
  // runner emit them normally.
  if (is_boundary(lhs_text)) {
    return;
  }

  // If constprop (or any earlier pass) has already proven the LHS to be a
  // known compile-time constant, leave parking off so constprop's
  // classify_statement::drop fires and the stmt vanishes outright. Parking
  // here would later flush the stmt and bypass that drop, regressing the
  // current behavior.
  //
  // EXCEPT for `mut`-declared names: constprop's classify_statement keeps
  // every store to a mut var (the mut-store guard, see upass_constprop.cpp), so
  // there is no drop to defer to. Park comptime mut writes here so the
  // coalescer's own DSE supersedes the dead ones; the surviving last write is
  // emitted at flush (flush_one never comptime-drops a mut store).
  if (!mut_decl_names.contains(lhs_strip) && is_comptime(lhs_strip)) {
    return;
  }

  // Park ONLY names written more than once (prescan_repeat_writes) — a write-once
  // name has nothing to DSE, so parking it just costs a park + end-of-scope
  // flush. A forced `coalescer:1` parks everything (skips the pre-scan filter).
  if (!enabled_forced && !repeat_names_.contains(lhs_strip)) {
    return;
  }

  // A parked op keeps operand names, not values. For "a = b; b = x"
  // replaying the first store at scope exit could read the new b, or
  // fold it to x. Consume a changeable operand at the source location.
  if (reads_mutable) {
    stat_dse_dropped += pending.erase(lhs_text);
    return;
  }
  park_current(lhs_text);
}

void uPass_coalescer::park_current(const std::string& lhs) {
  // DSE: if a pending for this LHS already exists, discard it. The new write
  // strictly supersedes the old since no read intervened (any read would
  // have flushed in handle_op above).
  auto it = pending.find(lhs);
  if (it != pending.end()) {
    ++stat_dse_dropped;
    pending.erase(it);
  }

  pending.emplace(lhs, lm->get_current_nid());
  ++stat_parked;
  parked_current_stmt = true;
}

void uPass_coalescer::end_run() {
  if (livehd::debug::env<"LHD_UPASS_STATS">() == nullptr) {
    return;
  }
  const auto& ln = lm->get_lnast();
  std::print(stderr,
             "uPass stats [coalescer]: parked={} dse_dropped={} flushed={} flush_all_calls={} flush_all_keys={} (avg "
             "pending {:.1f}) unit={} timecheck_off={} enabled={}\n",
             stat_parked, stat_dse_dropped, stat_flushed, stat_flush_all_calls, stat_flush_all_keys,
             stat_flush_all_calls > 0 ? static_cast<double>(stat_flush_all_keys) / static_cast<double>(stat_flush_all_calls) : 0.0,
             ln ? ln->get_top_module_name() : "<null>", ln && ln->is_timecheck_off(), enabled);
}

bool uPass_coalescer::flush_one(const std::string& name) {
  auto it = pending.find(name);
  if (it == pending.end()) {
    return false;
  }
  Lnast_nid src = it->second;
  pending.erase(it);

  // If by the time we flush, the LHS has become comptime-known (for example,
  // a later constprop fold in this walk resolved it), drop instead of
  // emit — matches what constprop's classify_statement would have voted on
  // the original emit path.
  //
  // EXCEPT a `mut`-declared name: constprop keeps comptime mut stores (the
  // mut-store guard), and a comptime-eliminated block (`if true{…}`, unrolled loop) may
  // read the bare mut ref expecting this store as its driver. So emit the
  // surviving mut store rather than comptime-dropping it — the coalescer's
  // DSE has already removed the superseded ones, leaving just the last write.
  if (!mut_decl_names.contains(std::string(strip_io_prefix(name))) && is_comptime(strip_io_prefix(name))) {
    return false;
  }

  if (runner_emit_at_fn) {
    runner_emit_at_fn(src);
    ++stat_flushed;
    return true;
  }
  return false;
}

void uPass_coalescer::flush_all() {
  ++stat_flush_all_calls;
  if (pending.empty()) {
    return;
  }
  stat_flush_all_keys += pending.size();
  // Snapshot keys first — flush_one mutates `pending`. flat_hash_map gives
  // unspecified iteration order, so sort the keys to keep the emitted order
  // deterministic across runs (matches the std::map behavior this replaced).
  std::vector<std::string> keys;
  keys.reserve(pending.size());
  for (const auto& kv : pending) {
    keys.emplace_back(kv.first);
  }
  std::sort(keys.begin(), keys.end());
  for (const auto& k : keys) {
    flush_one(k);
  }
}
