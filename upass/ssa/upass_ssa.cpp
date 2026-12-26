// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "upass_ssa.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdlib>
#include <format>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <print>
#include <string>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_split.h"
#include "array_dim.hpp"
#include "debug_env.hpp"
#include "diag.hpp"
#include "hlop/dlop.hpp"
#include "io_port_rules.hpp"
#include "lnast_ntype.hpp"
#include "program_order.hpp"
#include "range_bits.hpp"
#include "ssa_demote.hpp"
#include "str_tools.hpp"

namespace {

// A field spelled like a type is quoted (`U0`). Inside a dotted leaf name the
// quotes are dropped (unless it holds whitespace), so every reader agrees.
std::string_view unquote_field(std::string_view f) {
  if (f.size() >= 2 && f.front() == '`' && f.back() == '`' && std::none_of(f.begin(), f.end(), [](unsigned char c) { return std::isspace(c) != 0; })) {
    return f.substr(1, f.size() - 2);
  }
  return f;
}
// Returns true for LNAST statement types whose first child is the write
// destination (LHS) and whose remaining children are read operands (RHS).
// This range covers: dp_assign, declare, store, delay_assign, all arithmetic/
// logic/comparison/shift/bit-manipulation ops up to `ge` inclusive.
// (`assign` was deleted; `dp_assign` is now the low anchor. store/declare are
// in range; the caller excludes declare + store-as-tuple_set from versioning.)
// Excluded: if, for, while, func_*, stmts, io, top, ref, const, tuple_*,
// attr_*, cassert, type_*, and all type-leaf nodes.
constexpr bool stmt_has_dest(Lnast_ntype::Lnast_ntype_int t) { return t >= Lnast_ntype::Lnast_ntype_dp_assign && t <= Lnast_ntype::Lnast_ntype_ge; }

// Statement kinds whose subtree is a SEPARATE name scope or pure name/type
// structure — the ONLY statements process_child copies verbatim. Everything
// else defaults to copy_with_rename, so an operand read not explicitly
// excepted follows the live rename_map and a NEW statement kind fails CORRECT
// (reads bind the live version) instead of failing STALE (reads silently kept
// the base name, which downstream binds to the declaration-time value — the
// escape hatch behind the arr[i]=v, tuple_get-index and clock_pin stale-read
// miscompiles).
//  - declare/type_spec: the name child plus a TYPE subtree (whose refs are
//    field labels / comptime params typecheck resolves by base name).
//  - for/while: own iteration scope; the runner unrolls them into plain stmts
//    blocks which the NEXT elaboration round SSAs inline.
//  - func_def + func_* family: a lambda body is a separate scope; the outer
//    rename_map must not leak in (func_call is handled separately — its
//    ARGUMENTS are reads of this scope).
constexpr bool stmt_is_scope_barrier(Lnast_ntype::Lnast_ntype_int t) {
  return Lnast_ntype::is_declare(t) || Lnast_ntype::is_type_spec(t) || Lnast_ntype::is_io(t) || Lnast_ntype::is_for(t) || Lnast_ntype::is_while(t)
         || Lnast_ntype::is_func_def(t) || Lnast_ntype::is_func_does(t) || Lnast_ntype::is_func_equals(t) || Lnast_ntype::is_func_in(t)
         || Lnast_ntype::is_func_has(t) || Lnast_ntype::is_func_case(t) || Lnast_ntype::is_func_break(t) || Lnast_ntype::is_func_continue(t)
         || Lnast_ntype::is_func_return(t);
}

// Parse the bits/is_signed from a prim_type_uint/prim_type_sint subtree
// (or any other type ntype). Returns {bits=0, is_signed=true} on miss.
struct Type_info {
  int32_t bits = 0;
  bool is_signed = true;
  Io_kind kind = Io_kind::none;
  Io_sig sig = Io_sig::none;  // `Clock`/`Reset` (kind == boolean)
  bool has_range = false;     // explicit `int(min,max)` bounds (both known, fit i64)
  int64_t range_min = 0;
  int64_t range_max = 0;
  // Both bounds known but past an i64 (see Lnast_io_entry::wide_range_min).
  std::optional<Dlop> wide_range_min;
  std::optional<Dlop> wide_range_max;
  // `[N]T` port: packed bus of N lanes (see Lnast_io_entry).
  int64_t array_size = 0;
  int32_t elem_bits = 0;
  bool elem_signed = false;
  bool elem_bool = false;
  std::vector<int64_t> inner_dims;  // `[N][M]T`: {M} (Lnast_io_entry::inner_dims)
  // Deferred generic-width bound leaves (see Lnast_io_entry::bound_max_text).
  std::string bound_max_text;
  std::string bound_min_text;
};
Type_info type_info_from(const std::shared_ptr<Lnast>& lnast, Lnast_nid type_nid, const Type_info* element_alias = nullptr) {
  Type_info ti;
  if (type_nid.is_invalid()) {
    return ti;
  }
  const auto tty = lnast->get_type(type_nid);
  if (element_alias && Lnast_ntype::is_ref(tty)) {
    return *element_alias;
  }
  if (Lnast_ntype::is_comp_type_array(tty)) {
    // declare-style `comp_type_array(elem_type, const '[N]')`: the port is the
    // packed, unsigned N*W-bit bus; the element type rides separately so tolg
    // can register the lane view (signed lanes need their own sign).
    auto elem_nid = lnast->get_first_child(type_nid);
    auto len_nid = elem_nid.is_invalid() ? elem_nid : lnast->get_sibling_next(elem_nid);
    if (elem_nid.is_invalid() || len_nid.is_invalid()) {
      return ti;
    }
    // A generic element width (`v:[N]unsigned(bits=N)`): the ELEMENT's deferred
    // bound leaves, which the specializer folds and patches into the element.
    auto et = type_info_from(lnast, elem_nid, element_alias);
    if (et.kind == Io_kind::boolean) {
      et.bits = 1;
      et.is_signed = false;
    }
    ti.bound_max_text = et.bound_max_text;
    ti.bound_min_text = et.bound_min_text;
    if (!Lnast_ntype::is_const(lnast->get_type(len_nid))) {
      return ti;
    }
    const auto lanes = upass::array_dim_lanes(lnast->get_name(len_nid));
    if (!lanes) {
      return ti;  // a still-unfolded name, not a size (see array_dim.hpp)
    }
    const auto n = *lanes;
    if ((et.kind != Io_kind::integer && et.kind != Io_kind::boolean) || et.bits <= 0) {
      return ti;
    }
    // Validate the int64 product BEFORE narrowing to the int32 `bits` field.
    // 268435456 lanes x 8 bits is exactly 2^31, which wraps to INT32_MIN; tolg
    // then stamps a ONE-BIT port while the lane view it registers still carries
    // the untruncated array_size, so `a[i]` indexes lanes out of a 1-bit bus --
    // silently, and one lane fewer is a loud bad_alloc instead. The scalar path
    // caps its width the same way (prp2lnast kMaxIntTypeWidth).
    const int64_t total_bits = n * static_cast<int64_t>(et.bits);
    if (total_bits <= 0 || total_bits > std::numeric_limits<int32_t>::max()) {
      livehd::diag::sink().emit(livehd::diag::Diagnostic{
          .severity = livehd::diag::Severity::error,
          .code = "width-too-large",
          .category = "bitwidth",
          .pass = "upass.ssa",
          .message = std::format("array port packed width {} x {} bits is out of range (1..{})", n, et.bits, std::numeric_limits<int32_t>::max()),
          .span = lnast->span_of(len_nid)});
      return Type_info{};
    }
    ti.kind = Io_kind::integer;
    ti.array_size = n;
    ti.elem_bits = et.bits;
    ti.elem_signed = et.is_signed;
    ti.elem_bool = et.kind == Io_kind::boolean;
    if (et.array_size > 0) {
      // `[N][M]T`: the element is itself a packed row. Keep its dims, so the
      // port is not mistaken for N lanes of one wide integer, and the LEAF's
      // sign (a packed row is unsigned).
      ti.inner_dims.push_back(et.array_size);
      ti.inner_dims.insert(ti.inner_dims.end(), et.inner_dims.begin(), et.inner_dims.end());
      ti.elem_signed = et.elem_signed;
      ti.elem_bool = et.elem_bool;
    }
    ti.bits = static_cast<int32_t>(total_bits);
    ti.is_signed = false;
    return ti;
  }
  if (Lnast_ntype::is_prim_type_bool(tty)) {
    ti.kind = Io_kind::boolean;
    return ti;
  }
  if (Lnast_ntype::is_prim_type_clock_or_reset(tty)) {
    // `Clock`/`Reset`/`Clear`: a 1-bit Bool-shaped port that binds by type.
    ti.kind = Io_kind::boolean;
    ti.sig = Lnast_ntype::is_prim_type_clock(tty) ? Io_sig::clock : Lnast_ntype::is_prim_type_clear(tty) ? Io_sig::clear : Io_sig::reset;
    return ti;
  }
  if (Lnast_ntype::is_prim_type_string(tty)) {
    ti.kind = Io_kind::string;
    return ti;
  }
  if (Lnast_ntype::is_prim_type_int(tty)) {
    ti.kind = Io_kind::integer;
    // Canonical integer: derive bits/signed from the (max,min)
    // range children ("nil" = unbounded). signed ⇐ min<0; bits ⇐ both known.
    auto max_nid = lnast->get_first_child(type_nid);
    std::optional<Dlop> max_v;
    std::optional<Dlop> min_v;
    // A REF bound (a deferred generic width, e.g.
    // `unsigned(bits=N * 4)` on a generic lambda's port): keep both leaves'
    // text for the specializer; bits stays 0 so nothing reads a 1-bit port.
    if (!max_nid.is_invalid()) {
      const auto min_n = lnast->get_sibling_next(max_nid);
      const bool max_ref = Lnast_ntype::is_ref(lnast->get_type(max_nid));
      const bool min_ref = !min_n.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(min_n));
      if (max_ref || min_ref) {
        ti.bound_max_text = std::string(lnast->get_name(max_nid));
        ti.bound_min_text = min_n.is_invalid() ? std::string("nil") : std::string(lnast->get_name(min_n));
      }
    }
    if (!max_nid.is_invalid() && Lnast_ntype::is_const(lnast->get_type(max_nid))) {
      auto v = Dlop::from_pyrope(lnast->get_name(max_nid));
      if (v->is_integer()) {
        max_v = *v;
      }
      auto min_nid = lnast->get_sibling_next(max_nid);
      if (!min_nid.is_invalid() && Lnast_ntype::is_const(lnast->get_type(min_nid))) {
        auto mv = Dlop::from_pyrope(lnast->get_name(min_nid));
        if (mv->is_integer()) {
          min_v = *mv;
        }
      }
    }
    ti.is_signed = !(min_v && !min_v->is_negative());  // unsigned only when min known ≥ 0
    // bits from the bound Consts via get_signed_bits() (signed width; drop the sign
    // bit when unsigned) — no to_i, handles >64-bit bounds.
    if (max_v && min_v && max_v->is_integer() && min_v->is_integer()) {
      if (!min_v->is_negative()) {
        ti.bits = static_cast<int32_t>(max_v->get_payload_bits());
      } else {
        ti.bits = static_cast<int32_t>(std::max<int64_t>(max_v->get_signed_bits(), min_v->get_signed_bits()));
      }
      // Keep the EXACT declared bounds for range-precise overload dispatch (the
      // `bits` window above only approximates `int(min,max)`).
      if (max_v->is_just_i64() && min_v->is_just_i64()) {
        ti.has_range = true;
        ti.range_min = min_v->to_just_i64();
        ti.range_max = max_v->to_just_i64();
      } else {
        ti.wide_range_min = min_v;
        ti.wide_range_max = max_v;
      }
    }
  }
  return ti;
}

// Every `drive`/`pad` attribute must name a companion the consumers can rely on (see Lnast_io_entry::drive). The widths
// of a template are unknown; each specialization is checked instead. `site` locates the attribute of a port.
void check_release_pairs(const Lnast& ln, const std::vector<Lnast_io_entry>& inputs, const std::vector<Lnast_io_entry>& outputs,
                         const absl::flat_hash_map<std::string, Lnast_nid>& site) {
  const auto paired = [](const Lnast_io_entry& e) { return !e.drive.empty() || !e.pad.empty(); };
  if (std::ranges::none_of(inputs, paired) && std::ranges::none_of(outputs, paired)) {
    return;
  }
  using Port_map = absl::flat_hash_map<std::string_view, const Lnast_io_entry*>;
  const auto by_name = [](const std::vector<Lnast_io_entry>& ports) {
    Port_map map;
    map.reserve(ports.size());
    for (const auto& e : ports) {
      map.try_emplace(e.name, &e);
    }
    return map;
  };
  const Port_map input_map = by_name(inputs);
  const Port_map output_map = by_name(outputs);
  const auto find = [&](const std::vector<Lnast_io_entry>& ports, std::string_view name) -> const Lnast_io_entry* {
    const auto& map = &ports == &inputs ? input_map : output_map;
    const auto it = map.find(name);
    return it == map.end() ? nullptr : it->second;
  };
  const auto width = [](const Lnast_io_entry& e) { return e.kind == Io_kind::boolean ? 1 : e.bits; };
  absl::flat_hash_map<std::string, std::string> used;  // companion -> the port that names it
  for (const auto* ports : {&inputs, &outputs}) {
    const bool is_input = ports == &inputs;
    for (const auto& e : *ports) {
      const auto refuse = [&](std::string_view key, std::string_view value, std::string_view why, std::string_view hint) {
        auto it = site.find(e.name);
        if (it == site.end()) {
          it = site.find(e.name.substr(0, e.name.find('.')));  // a leaf of a record port
        }
        const auto msg = std::format("port `{}` of `{}` has `{}={}`: {}", e.name, ln.get_top_module_name(), key, value, why);
        livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                           .code = "port-release-pair",
                                                           .category = "type",
                                                           .pass = "upass.ssa",
                                                           .message = msg,
                                                           .span = it == site.end() ? livehd::diag::Span{} : ln.span_of_nearest(it->second),
                                                           .hint = std::string(hint)});
        throw std::runtime_error(msg);
      };
      const auto check = [&](std::string_view key, const std::string& value, bool to_input) {
        const auto* c = find(to_input ? inputs : outputs, value);
        const std::string_view side = to_input ? "input" : "output";
        if (value == e.name) {
          refuse(key, value, "a port can not be its own companion", "name another port of the same width");
        }
        if (c == nullptr) {
          const bool other = find(to_input ? outputs : inputs, value) != nullptr;
          refuse(key, value, std::format("there is no {} `{}`{}", side, value, other ? " (it is on the other side)" : ""),
                 std::format("declare `{}` as an {} of the same width", value, side));
        }
        if (const auto [it, fresh] = used.try_emplace(value, e.name); !fresh) {
          refuse(key, value, std::format("`{}` already names it", it->second), "give each port its own companion");
        }
        if (ln.is_template()) {
          return;
        }
        if (width(e) <= 0 || width(*c) <= 0) {
          refuse(key, value, std::format("`{}` has no declared width", width(e) <= 0 ? e.name : value), "declare both ports with the same number of bits");
        }
        if (width(e) != width(*c)) {
          refuse(key, value, std::format("the widths differ ({} and {} bits)", width(e), width(*c)), "declare both ports with the same number of bits");
        }
        if (key == "drive" && c->kind != Io_kind::boolean && c->is_signed) {
          refuse(key, value, "a drive mask is unsigned", std::format("declare `{}` as `U{}`", value, width(e)));
        }
      };
      if (!e.drive.empty()) {
        check("drive", e.drive, is_input);
        if (const auto* c = find(*ports, e.drive); !c->drive.empty() || !c->pad.empty()) {
          refuse("drive", e.drive, "a drive mask can not be released itself", "drop the attributes of the companion");
        }
      }
      if (!e.pad.empty()) {
        if (is_input || e.drive.empty()) {
          refuse("pad", e.pad, "`pad` goes on an output that also has `drive`", "write `p:T:[drive=<mask output>, pad=<input>]`");
        }
        check("pad", e.pad, /*to_input=*/true);
      }
    }
  }
}
}  // namespace

// ── is_user_var ──────────────────────────────────────────────────────────────
bool uPass_ssa::is_user_var(std::string_view name) {
  if (name.empty()) {
    return false;
  }
  // Compiler-generated temporaries (`%`-prefixed) — already unique per
  // func_extract, and never re-versioned.
  if (Lnast::is_tmp(name)) {
    return false;
  }
  return true;
}

// ── copy_subtree ─────────────────────────────────────────────────────────────
void uPass_ssa::copy_subtree(const std::shared_ptr<Lnast>& src, const Lnast_nid& src_nid, const std::shared_ptr<Lnast>& dst, const Lnast_nid& dst_parent) {
  src->copy_subtree(src_nid, *dst, dst_parent);
}

// ── copy_with_rename ─────────────────────────────────────────────────────────
void uPass_ssa::copy_with_rename(const std::shared_ptr<Lnast>& src, const Lnast_nid& src_nid, const std::shared_ptr<Lnast>& dst, const Lnast_nid& dst_parent,
                                 const absl::flat_hash_map<std::string, std::string>& rename_map) {
  auto type = src->get_type(src_nid);
  Lnast_nid new_nid;
  if (Lnast_ntype::is_ref(type)) {
    // Heterogeneous lookup: no temporary std::string allocation per ref.
    std::string_view name = src->get_name(src_nid);
    auto it = rename_map.find(name);
    new_nid = dst->add_child(dst_parent, type);
    if (it != rename_map.end()) {
      dst->set_name(new_nid, it->second);
    } else {
      dst->set_name_id(new_nid, src->get_name_id(src_nid));
    }
  } else if (Lnast_ntype::is_const(type)) {
    new_nid = dst->add_child(dst_parent, type);
    dst->set_name_id(new_nid, src->get_name_id(src_nid));
  } else if (Lnast_ntype::is_invalid(type)) {
    new_nid = dst->add_child(dst_parent, Lnast_node::create_invalid());
  } else {
    new_nid = dst->add_child(dst_parent, type);
  }
  // Carry (same-locator: the staging body replaces src's own body).
  if (Lnast::srcid_carries(type)) {
    dst->set_srcid(new_nid, src->get_srcid(src_nid));
  }
  for (auto child : src->children(src_nid)) {
    // A named tuple-literal field `store(ref key, val)` under a tuple_add: the
    // key is a structural FIELD LABEL, not a variable read — renaming it (the
    // module also has a var of that name, e.g. a struct field `data` next to a
    // local `data`) corrupts the bundle's field name, so a later expansion
    // against the callee's flattened `port.key` leaf params (or a `t.key`
    // read) can never match. Copy the key verbatim; only the value follows the
    // rename map. (Same rule as a func_call named-arg formal, above.)
    if (Lnast_ntype::is_tuple_add(type) && Lnast_ntype::is_store(src->get_type(child))) {
      auto st = dst->add_child(new_nid, Lnast_ntype::create_store());
      if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
        dst->set_srcid(st, src->get_srcid(child));
      }
      bool first_field_child = true;
      for (auto c2 : src->children(child)) {
        if (first_field_child) {
          copy_subtree(src, c2, dst, st);  // field key — verbatim
          first_field_child = false;
        } else {
          copy_with_rename(src, c2, dst, st, rename_map);  // field value — a read
        }
      }
      continue;
    }
    copy_with_rename(src, child, dst, new_nid, rename_map);
  }
}

// ── run ──────────────────────────────────────────────────────────────────────
void uPass_ssa::run(const std::shared_ptr<Lnast>& lnast, const std::vector<std::shared_ptr<Lnast>>* all_units_, bool allow_stream_ssa) {
  lnast->set_stream_ssa(false);
  lnast->set_stream_ssa_names({});
  // From here on a register name is the flop output, position independent.
  upass::lower_program_order(lnast, all_units_);
  auto root = lnast->get_root();

  // ── Demote stale SSA versions from a prior run ──────────────────────────
  // A reloaded forest (an `ln:` import, or a `lhd compile ln:DIR` recompile)
  // carries body names from a PRIOR SSA pass (`<base>___ssa_<N>`). The
  // `___ssa_` namespace is PRIVATE to a single SSA run: this run re-mints
  // `<base>___ssa_<N>` for the same base, so a merge-back store aliases the
  // stale version onto the freshly-minted one and collapses to a self-store
  // (`_mux_3___ssa_1 = _mux_3___ssa_1` -> the "irrelevant assignment" error
  // in the runner). A freshly-parsed body never contains `___ssa_` (only SSA
  // mints it), so any `___ssa_<digits>` seen at SSA entry is necessarily
  // stale — demote it out of the private namespace (`___ssa_<N>` -> `__w<N>`,
  // the same move pass.prp_writer makes on emit) so this run versions freely
  // without collision. A consistent rename keeps every def/use linked.
  //
  // `__wN` is NOT a free namespace: prp_writer emits it into generated sources
  // (`lnast_prp_writer.cpp` strip_prefix), so a body can already hold a
  // source-authored `x__w2` when `x___ssa_2` demotes onto it — silently
  // aliasing two distinct variables, which constprop then folds to a constant.
  // So the target is checked against the names ALREADY in this body (and
  // against targets already handed out) and bumped until it is free. The map
  // keeps the rename consistent: every occurrence of one stale name lands on
  // the same demoted name, which is what preserves the def/use links.
  const bool has_stale_ssa = !upass::demote_stale_ssa(*lnast, root).empty();

  // ── Detect post-func_extract shape: top must have an 'io' child ──────────
  bool found_io = false;
  bool found_stmts = false;
  Lnast_nid io_nid;
  Lnast_nid stmts_nid;

  for (auto child : lnast->children(root)) {
    const auto t = lnast->get_type(child);
    if (Lnast_ntype::is_io(t)) {
      io_nid = child;
      found_io = true;
    }
    if (Lnast_ntype::is_stmts(t)) {
      stmts_nid = child;
      found_stmts = true;
    }
  }
  if (!found_io || !found_stmts) {
    return;  // Not a post-func_extract function LNAST — nothing to do.
  }

  // ── Walk io's two tuple_add children (inputs, outputs) ──────────────────
  //
  // Each child is a `tuple_add` whose children are arg-shape assigns:
  //   assign(ref name, const default-or-ref-marker, type-subtree?)
  // A composite tuple type has the 3rd child as a `tuple_add` of recursive
  // assigns. We flatten those into dotted leaf names (`ar.x`, `ar.y`) and
  // populate io_meta in the same order. The flat form is also re-emitted in
  // the staging tree's io node so the post-SSA dump shows the expanded
  // signature.
  Lnast_nid in_tup_nid;
  Lnast_nid out_tup_nid;
  {
    auto it = lnast->children(io_nid).begin();
    auto end = lnast->children(io_nid).end();
    if (it != end) {
      in_tup_nid = *it;
      ++it;
    }
    if (it != end) {
      out_tup_nid = *it;
    }
  }

  Lnast_tree_io& meta = lnast->io_meta();

  // Build flat (name, bits, is_signed, is_ref) tuples. Recursive helper:
  // when an assign's type slot is a `tuple_add`, expand each field with a
  // dotted-name prefix; otherwise emit one leaf entry.
  using Flat_field = Lnast_io_entry;
  std::vector<Flat_field> flat_inputs;
  std::vector<Flat_field> flat_outputs;
  absl::flat_hash_map<std::string, Lnast_nid> input_slots;
  bool saw_composite_port = false;

  // An `a:[N]T` port's array view, as it stood BEFORE this rebuild. uPass_ssa's
  // own staging io re-emits every leaf as a flat prim_type_int (the packed
  // width), so the second time a unit passes through here -- a `comb` restored
  // from an `ln:` directory, where the manifest carries io_meta but the tree
  // no longer carries comp_type_array -- re-deriving from the tree alone would
  // drop array_size to 0 and lnast.tolg would then lower `a[i]` against the raw
  // bus. Carry the view across the overwrite; the packed width has to agree, so
  // a genuinely changed port cannot inherit a stale one.
  struct Array_view {
    int64_t size = 0;
    int32_t elem_bits = 0;
    bool elem_signed = false;
    bool elem_bool = false;
    std::vector<int64_t> inner_dims;
  };
  // By VALUE, not by pointer into meta.inputs/meta.outputs: those two vectors
  // are replaced wholesale a few lines below, and a pointer that is merely
  // still-valid-today is a trap for the next edit that moves the restore call.
  absl::flat_hash_map<std::string, Array_view> prior_array_view;
  // Likewise a `Clock`/`Reset` port: the staging io re-emits a Bool-kind port
  // with no type child, so a second pass would read it back untyped.
  absl::flat_hash_map<std::string, Io_sig> prior_sig;
  for (const auto* v : {&meta.inputs, &meta.outputs}) {
    for (const auto& e : *v) {
      if (e.array_size > 0 && e.elem_bits > 0) {
        prior_array_view.insert_or_assign(e.name, Array_view{e.array_size, e.elem_bits, e.elem_signed, e.elem_bool, e.inner_dims});
      }
      if (e.sig != Io_sig::none) {
        prior_sig.insert_or_assign(e.name, e.sig);
      }
    }
  }
  // The structural IO tree is copied during specialization. Retain array
  // declarations from the owning unit, including fields of imported types.
  struct Array_type_source {
    std::shared_ptr<Lnast> unit;
    Lnast_nid node;
  };
  absl::flat_hash_map<std::string, Array_type_source> array_type;

  auto restore_array_view = [&](std::vector<Flat_field>& fields) {
    for (auto& f : fields) {
      if (const auto sit = prior_sig.find(f.name);
          sit != prior_sig.end() && f.sig == Io_sig::none && f.bits == 0 && f.array_size == 0 && (f.kind == Io_kind::none || f.kind == Io_kind::boolean)) {
        f.kind = Io_kind::boolean;
        f.sig = sit->second;
      }
      if (f.array_size > 0) {
        continue;
      }
      const auto it = prior_array_view.find(f.name);
      if (it == prior_array_view.end() || it->second.size * it->second.elem_bits != f.bits) {
        continue;
      }
      f.array_size = it->second.size;
      f.elem_bits = it->second.elem_bits;
      f.elem_signed = it->second.elem_signed;
      f.elem_bool = it->second.elem_bool;
      f.inner_dims = it->second.inner_dims;
    }
  };

  // Read a `stages(min,max)` node's two const children. A `nil`
  // text (the `@[]` explicit no-check opt-out on a mod output) harvests as
  // -1: distinguishable from a declared `@[0]` (which IS a real check that a
  // mod output is a combinational feedthrough).
  auto read_stages = [&](Lnast_nid st_nid) -> std::pair<int32_t, int32_t> {
    int32_t smin = 0;
    int32_t smax = 0;
    auto c = lnast->get_first_child(st_nid);
    if (!c.is_invalid() && Lnast_ntype::is_const(lnast->get_type(c))) {
      if (lnast->get_name(c) == "nil") {
        smin = -1;
      } else if (auto v = Dlop::from_pyrope(lnast->get_name(c)); v && v->is_integer() && v->is_just_i64()) {
        smin = static_cast<int32_t>(v->to_just_i64());
      }
      auto c2 = lnast->get_sibling_next(c);
      if (!c2.is_invalid() && Lnast_ntype::is_const(lnast->get_type(c2))) {
        if (lnast->get_name(c2) == "nil") {
          smax = -1;
        } else if (auto v2 = Dlop::from_pyrope(lnast->get_name(c2)); v2 && v2->is_integer() && v2->is_just_i64()) {
          smax = static_cast<int32_t>(v2->to_just_i64());
        }
      }
    }
    return {smin, smax};
  };
  // A generic pipe depth (`pipe[N] f<N=2>`) rides its output's stages node as
  // `ref N` until the specializer substitutes the bound constant
  // (prp2lnast). read_stages reads it as (0,0); keep the ref names so the
  // rebuilt io below re-emits them. Without this a template body that SSA had
  // to rewrite (any reassigned `mut`) lost its depth, and every
  // specialization got latency 0 (`stage[2]` on its result was rejected).
  std::pair<std::string, std::string> stage_refs_ctx;
  absl::flat_hash_map<std::string, std::pair<std::string, std::string>> deferred_stage_refs;  // leaf -> (min, max) text
  auto read_stage_refs = [&](Lnast_nid st_nid) {
    auto c = lnast->get_first_child(st_nid);
    if (c.is_invalid()) {
      return;
    }
    auto c2 = lnast->get_sibling_next(c);
    if (c2.is_invalid()) {
      c2 = c;
    }
    if (!Lnast_ntype::is_ref(lnast->get_type(c)) && !Lnast_ntype::is_ref(lnast->get_type(c2))) {
      return;
    }
    stage_refs_ctx = {std::string(lnast->get_name(c)), std::string(lnast->get_name(c2))};
  };

  // ── Named port types (`req:Req_t`, `a:pk.Byte`, `p:Pair_t`) ──────────────
  // A named type resolves to the unit that declares it: its
  // `declare(<name>, <type>, 'type')` (a scalar alias carries the type there, a
  // tuple type carries prim_type_none followed by one `type_spec(<name>.<field>,
  // <type>)` row per field). An import binding is looked up where the name is
  // spelled -- this unit's body prologue replays `func_call(pk, 'import',
  // 'dir/types')`, a file shell binds `store(pk, %t)` after the call -- so the
  // binding need not match the file stem, and a single-entry import
  // (`import("dir/types.Pair_t")`) names the member itself. Any other name is
  // local: the unit or one of its enclosing units (`file.top.inner` ->
  // `file.top` -> `file`) declares it.
  //
  // The lookups are built lazily and memoized for the run: a unit may have many
  // named-type ports, and every one used to rescan the same statements.
  struct Named_type {
    std::shared_ptr<Lnast> unit;
    std::string member;
  };
  absl::flat_hash_map<std::string_view, std::shared_ptr<Lnast>> units_by_name;
  const auto unit_named = [&](std::string_view name) -> std::shared_ptr<Lnast> {
    if (units_by_name.empty()) {
      for (const auto& ex : *all_units_) {
        if (ex != nullptr) {
          units_by_name.try_emplace(ex->get_top_module_name(), ex);
        }
      }
    }
    const auto it = units_by_name.find(name);
    return it == units_by_name.end() ? nullptr : it->second;
  };
  const auto first_stmts = [](const Lnast& ln) -> Lnast_nid {
    for (auto top : ln.children(ln.get_root())) {
      if (Lnast_ntype::is_stmts(ln.get_type(top))) {
        return top;
      }
    }
    return Lnast_nid{};
  };
  // Per unit: import binding -> unquoted unit text.
  absl::flat_hash_map<const Lnast*, absl::flat_hash_map<std::string, std::string>> import_bindings;
  const auto import_text_of = [&](const Lnast& ln, std::string_view binding) -> std::optional<std::string> {
    auto [cached, fresh] = import_bindings.try_emplace(&ln);
    if (fresh) {
      cached->second = ln.top_level_import_bindings();
    }
    const auto it = cached->second.find(binding);
    return it == cached->second.end() ? std::nullopt : std::optional<std::string>(it->second);
  };
  // Per unit: type name -> its `declare(<member>, <type>, 'type')`.
  absl::flat_hash_map<const Lnast*, absl::flat_hash_map<std::string, Lnast_nid>> type_decls;
  const auto type_decl_of = [&](const Named_type& nt) -> Lnast_nid {
    const auto& ex = *nt.unit;
    auto [cached, fresh] = type_decls.try_emplace(&ex);
    if (fresh) {
      if (const auto stmts = first_stmts(ex); !stmts.is_invalid()) {
        for (auto stmt : ex.children(stmts)) {
          if (!Lnast_ntype::is_declare(ex.get_type(stmt))) {
            continue;
          }
          const auto n_nid = ex.get_first_child(stmt);
          const auto t_nid = n_nid.is_invalid() ? n_nid : ex.get_sibling_next(n_nid);
          const auto m_nid = t_nid.is_invalid() ? t_nid : ex.get_sibling_next(t_nid);
          if (!m_nid.is_invalid() && Lnast_ntype::is_ref(ex.get_type(n_nid)) && Lnast_ntype::is_const(ex.get_type(m_nid)) && ex.get_name(m_nid) == "type") {
            cached->second.try_emplace(std::string(ex.get_name(n_nid)), stmt);
          }
        }
      }
    }
    const auto it = cached->second.find(nt.member);
    return it == cached->second.end() ? Lnast_nid{} : it->second;
  };
  // Another unit exports only its `pub type`s. A unit that is loaded but does
  // not export the member is a user error (`why`); a unit that is not loaded
  // here says nothing.
  const auto imported = [&](const std::shared_ptr<Lnast>& unit, std::string member, std::string_view spelled, std::string& why) -> std::optional<Named_type> {
    if (unit == nullptr) {
      return std::nullopt;
    }
    const auto& pubs = unit->get_pub_list();
    if (std::none_of(pubs.begin(), pubs.end(), [&](const Lnast_pub_entry& p) { return p.kind == "type" && p.name == member; })) {
      // A `pub const Hue = enum(…)` is a type through its hidden integer
      // encoding alias (user ruling 2026-09-28 (29)).
      if (std::any_of(pubs.begin(), pubs.end(), [&](const Lnast_pub_entry& p) { return p.name == member; })) {
        if (Named_type enc{unit, Lnast::enum_encoding_type(member)}; !type_decl_of(enc).is_invalid()) {
          return enc;
        }
      }
      Named_type nt{unit, member};
      why = type_decl_of(nt).is_invalid() ? std::format("`{}` is not a type (`{}` declares no `type {}`)", spelled, unit->get_top_module_name(), member)
                                          : std::format("type `{}` of `{}` is not `pub`", member, unit->get_top_module_name());
      return std::nullopt;
    }
    return Named_type{unit, std::move(member)};
  };
  // (context unit, spelled name) -> (the type, or why it is not one).
  absl::flat_hash_map<std::pair<const Lnast*, std::string>, std::pair<std::optional<Named_type>, std::string>> resolved_types;

  const auto resolve_named_type = [&](const std::shared_ptr<Lnast>& ctx, const std::string& type_name, std::string& why) -> std::optional<Named_type> {
    if (all_units_ == nullptr || ctx == nullptr) {
      return std::nullopt;
    }
    auto [cached, fresh] = resolved_types.try_emplace(std::pair<const Lnast*, std::string>{ctx.get(), type_name});
    auto& [result, reason] = cached->second;
    if (fresh) {
      if (const auto dot = type_name.rfind('.'); dot != std::string::npos) {
        const auto binding = type_name.substr(0, dot);
        const auto text = import_text_of(*ctx, binding);
        result = imported(unit_named(text ? *text : binding), type_name.substr(dot + 1), type_name, reason);
      } else if (const auto text = import_text_of(*ctx, type_name)) {
        if (const auto mdot = text->rfind('.'); mdot != std::string::npos) {
          result = imported(unit_named(std::string_view(*text).substr(0, mdot)), text->substr(mdot + 1), type_name, reason);
        }
      } else {
        for (std::string unit{ctx->get_top_module_name()};;) {
          if (auto ex = unit_named(unit)) {
            if (Named_type nt{ex, type_name}; !type_decl_of(nt).is_invalid()) {
              result = std::move(nt);
              break;
            }
          }
          const auto udot = unit.rfind('.');
          if (udot == std::string::npos) {
            break;
          }
          unit.resize(udot);
        }
      }
    }
    why = reason;
    return result;
  };

  std::function<void(Lnast_nid, const std::string&, bool, std::vector<Flat_field>&, int32_t, int32_t)> flatten_assign;
  // Both inline and named port records use the same lane-major layout.
  const auto replicate_lanes = [&](const std::shared_ptr<Lnast>& unit, Lnast_nid site, const std::string& full, int64_t lanes,
                                   std::vector<Flat_field>& out, size_t before) {
    const auto fields = out.size() - before;
    constexpr size_t kMaxRecordLeaves = 1U << 16;
    if (fields > kMaxRecordLeaves / lanes) {
      const auto msg = std::format("array port `{}` exceeds {} scalar fields", full, kMaxRecordLeaves);
      livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                         .code = "width-too-large",
                                                         .category = "bitwidth",
                                                         .pass = "upass.ssa",
                                                         .message = msg,
                                                         .span = unit->span_of_nearest(site)});
      throw std::runtime_error(msg);
    }
    for (int64_t i = 1; i < lanes; ++i) {
      const auto lane_prefix = full + "." + std::to_string(i);
      for (size_t j = 0; j < fields; ++j) {
        auto f = out[before + j];
        const auto source = f.name;
        f.name = lane_prefix + source.substr(full.size() + 2);
        if (const auto it = array_type.find(source); it != array_type.end()) {
          auto origin = it->second;
          array_type.emplace(f.name, origin);
        }
        out.emplace_back(std::move(f));
      }
    }
  };
  // Expand a named TUPLE type into its leaves under `full` (a field typed by
  // another named type recurses in the scope of the unit that declares it).
  // `ti` receives a scalar alias's type instead. False when the name resolves
  // to nothing; `why` then says why when that is a user error.
  std::function<bool(const std::shared_ptr<Lnast>&, const std::string&, const std::string&, bool, std::vector<Flat_field>&, int32_t, int32_t, Type_info&, int,
                     std::string&)>
      expand_named_type;
  expand_named_type = [&](const std::shared_ptr<Lnast>& ctx, const std::string& type_name, const std::string& full, bool expand_tuple,
                          std::vector<Flat_field>& out, int32_t smin, int32_t smax, Type_info& ti, int depth, std::string& why) -> bool {
    const auto nt = depth < 16 ? resolve_named_type(ctx, type_name, why) : std::nullopt;
    if (!nt) {
      // `const Color = enum(…)` binds a value, not a `type`, but it is a type
      // through its hidden integer encoding alias (user ruling 2026-09-28 (29)).
      if (depth >= 16 || !why.empty() || type_name.find('.') != std::string::npos) {
        return false;
      }
      const auto enc = resolve_named_type(ctx, Lnast::enum_encoding_type(type_name), why);
      if (!enc) {
        return false;
      }
      const auto& ex = *enc->unit;
      ti = type_info_from(enc->unit, ex.get_sibling_next(ex.get_first_child(type_decl_of(*enc))));
      return ti.kind != Io_kind::none;
    }
    const auto decl = type_decl_of(*nt);
    if (decl.is_invalid()) {
      return false;
    }
    const auto& ex = *nt->unit;
    const auto t_nid = ex.get_sibling_next(ex.get_first_child(decl));
    if (Lnast_ntype::is_ref(ex.get_type(t_nid))) {  // an alias of another named type
      return expand_named_type(nt->unit, std::string(ex.get_name(t_nid)), full, expand_tuple, out, smin, smax, ti, depth + 1, why);
    }
    if (!Lnast_ntype::is_prim_type_none(ex.get_type(t_nid))) {
      ti = type_info_from(nt->unit, t_nid);  // a scalar alias
      return ti.kind != Io_kind::none;
    }
    // An integer-encoded enum: its values are the unsigned integer range of the
    // hidden alias prp2lnast declares next to it (user ruling 2026-09-28 (29)).
    if (const auto enc = type_decl_of(Named_type{nt->unit, Lnast::enum_encoding_type(nt->member)}); !enc.is_invalid()) {
      ti = type_info_from(nt->unit, ex.get_sibling_next(ex.get_first_child(enc)));
      return ti.kind != Io_kind::none;
    }
    if (!expand_tuple) {
      return true;  // a tuple type left whole (a named `self`)
    }
    const auto field_prefix = nt->member + ".";
    bool any = false;
    // The rows follow the declare; a named field's `attr_set(<f>, 'typename',
    // …)` sits among them.
    for (auto row = ex.get_sibling_next(decl); !row.is_invalid() && (Lnast_ntype::is_type_spec(ex.get_type(row)) || Lnast_ntype::is_attr_set(ex.get_type(row)));
         row = ex.get_sibling_next(row)) {
      if (!Lnast_ntype::is_type_spec(ex.get_type(row))) {
        continue;
      }
      const auto f_nid = ex.get_first_child(row);
      const auto f_ty = f_nid.is_invalid() ? f_nid : ex.get_sibling_next(f_nid);
      if (f_ty.is_invalid() || !ex.get_name(f_nid).starts_with(field_prefix)) {
        continue;
      }
      any = true;
      const auto leaf = full + "." + std::string(ex.get_name(f_nid).substr(field_prefix.size()));
      Type_info field_ti = type_info_from(nt->unit, f_ty);
      if (Lnast_ntype::is_comp_type_array(ex.get_type(f_ty))) {
        const auto elem = ex.get_first_child(f_ty);
        const auto dim = upass::array_level_dim(ex, f_ty);
        if (!elem.is_invalid() && !dim.is_invalid() && Lnast_ntype::is_ref(ex.get_type(elem)) && Lnast_ntype::is_const(ex.get_type(dim))) {
          if (const auto lanes = upass::array_dim_lanes(ex.get_name(dim)); lanes && *lanes > 0) {
            const auto before = out.size();
            Type_info item;
            if (expand_named_type(nt->unit, std::string(ex.get_name(elem)), leaf + ".0", true, out, smin, smax, item, depth + 1, why)
                && out.size() > before) {
              replicate_lanes(nt->unit, f_ty, leaf, *lanes, out, before);
              continue;
            }
            out.resize(before);
          }
        }
        array_type.insert_or_assign(leaf, Array_type_source{nt->unit, f_ty});
      }
      if (Lnast_ntype::is_ref(ex.get_type(f_ty))
          && expand_named_type(nt->unit, std::string(ex.get_name(f_ty)), leaf, true, out, smin, smax, field_ti, depth + 1, why)
          && field_ti.kind == Io_kind::none) {
        continue;  // a nested tuple type: its leaves are in `out`
      }
      if (!why.empty()) {
        return false;
      }
      // Exactly the leaf the inline spelling (`x:(v:[2]u4, s:s3)`) flattens to.
      out.push_back({leaf, field_ti.bits, field_ti.is_signed, false, false, field_ti.kind, smin, smax, {}});
      out.back().array_size = field_ti.array_size;
      out.back().elem_bits = field_ti.elem_bits;
      out.back().elem_signed = field_ti.elem_signed;
      out.back().elem_bool = field_ti.elem_bool;
      out.back().inner_dims = field_ti.inner_dims;
      out.back().has_range = field_ti.has_range;
      out.back().range_min = field_ti.range_min;
      out.back().range_max = field_ti.range_max;
      out.back().wide_range_min = std::move(field_ti.wide_range_min);
      out.back().wide_range_max = std::move(field_ti.wide_range_max);
    }
    if (any) {
      saw_composite_port = true;
    } else if (why.empty()) {
      // Without this the port would harvest width-less (`input signed a`).
      why = std::format("type `{}` gives a port no width (an enum with payloads, or a tuple type without typed fields)", type_name);
    }
    return any;
  };
  // The frontend evaluates an aggregate default once, in the parameter prologue.
  // After flattening, each omitted port needs its own projection of that value.
  absl::flat_hash_map<std::string, std::vector<std::string>> default_fields;
  auto inherit_default = [&](const std::string& prefix, Lnast_nid slot, std::vector<Flat_field>& fields, size_t first) {
    if (slot.is_invalid() || !Lnast_ntype::is_const(lnast->get_type(slot)) || lnast->get_name(slot) != "__default") {
      return;
    }
    auto& paths = default_fields[Lnast_io_entry::default_value_name(prefix)];
    for (size_t i = first; i < fields.size(); ++i) {
      fields[i].has_default = true;
      input_slots.insert_or_assign(fields[i].name, slot);
      if (fields[i].name.size() > prefix.size() + 1) {  // a leaf that is the prefix itself has no field path
        paths.push_back(fields[i].name.substr(prefix.size() + 1));
      }
    }
  };
  absl::flat_hash_map<std::string, Lnast_nid> release_pair_site;  // port -> its first attribute, for the diagnostics
  flatten_assign = [&](Lnast_nid assign_nid, const std::string& prefix, bool collect_is_ref, std::vector<Flat_field>& out, int32_t inh_smin, int32_t inh_smax) {
    if (!Lnast_ntype::is_store(lnast->get_type(assign_nid))) {
      return;
    }
    // Every leaf this entry flattens to (directly, through a composite type or
    // a named tuple type) inherits the deferred generic depth in force when it
    // was pushed; the guard restores the enclosing one on every exit.
    struct Stage_refs_scope {
      std::pair<std::string, std::string>& ctx;
      absl::flat_hash_map<std::string, std::pair<std::string, std::string>>& map;
      std::vector<Flat_field>& leaves;
      size_t first;
      std::pair<std::string, std::string> saved;
      ~Stage_refs_scope() {
        if (!ctx.first.empty()) {
          for (size_t i = first; i < leaves.size(); ++i) {
            map.try_emplace(leaves[i].name, ctx);
          }
        }
        ctx = std::move(saved);
      }
    } stage_refs_scope{stage_refs_ctx, deferred_stage_refs, out, out.size(), stage_refs_ctx};
    auto name_nid = lnast->get_first_child(assign_nid);
    if (name_nid.is_invalid() || !Lnast_ntype::is_ref(lnast->get_type(name_nid))) {
      return;
    }
    auto leaf_name = std::string(lnast->get_name(name_nid));
    // prp2lnast carries an anonymous tuple-type entry (`v:(_:U4, _:U8)`) as the
    // marker `__pos<N>`: its leaf is the POSITION (`v.0`, `v.1`), which is how a
    // constant-index read `v[0]` and a positional call actual find it.
    if (!prefix.empty() && leaf_name.size() > 5 && leaf_name.starts_with("__pos")
        && std::all_of(leaf_name.begin() + 5, leaf_name.end(), [](char c) { return c >= '0' && c <= '9'; })) {
      leaf_name = leaf_name.substr(5);
    }
    if (!prefix.empty()) {
      leaf_name = std::string(unquote_field(leaf_name));
    }
    auto full = prefix.empty() ? leaf_name : prefix + "." + leaf_name;

    // `drive`/`pad` name whole ports: each leaf of a record port pairs with the
    // same leaf of the companion.
    struct Release_pair_scope {
      std::string drive;
      std::string pad;
      size_t prefix_size;
      std::vector<Flat_field>& leaves;
      size_t first;
      ~Release_pair_scope() {
        for (size_t i = first; i < leaves.size(); ++i) {
          const auto field = leaves[i].name.substr(prefix_size);
          leaves[i].drive = drive.empty() ? drive : drive + field;
          leaves[i].pad = pad.empty() ? pad : pad + field;
        }
      }
    };
    std::optional<Release_pair_scope> release_pair;
    if (prefix.empty()) {
      const auto drive = lnast->get_port_attr(assign_nid, "drive");
      const auto pad = lnast->get_port_attr(assign_nid, "pad");
      if (!drive.empty() || !pad.empty()) {
        release_pair.emplace(std::string(drive), std::string(pad), full.size(), out, out.size());
        for (auto c : lnast->children(assign_nid)) {
          if (Lnast_ntype::is_attr_set(lnast->get_type(c))) {
            release_pair_site.try_emplace(full, c);
          }
        }
      }
    }

    auto rhs_nid = lnast->get_sibling_next(name_nid);
    // The type child, wherever it sits: trees are append-only, so the generic
    // specializer injects `-> (r:T@[N])`'s concrete type after the re-emitted
    // stages slot (store(r, nil, stages, prim_type_int)).
    auto type_nid = lnast->get_port_type(assign_nid);

    // The stages(min,max) annotation. A composite entry's stages propagates to
    // every flattened leaf (each leaf is one output flop at the same depth).
    int32_t smin = inh_smin;
    int32_t smax = inh_smax;
    for (auto c : lnast->children(assign_nid)) {
      if (Lnast_ntype::is_stages(lnast->get_type(c))) {
        std::tie(smin, smax) = read_stages(c);
        read_stage_refs(c);
        break;
      }
    }

    // Composite tuple type → recurse on each inner assign with a dotted prefix.
    if (!type_nid.is_invalid() && Lnast_ntype::is_tuple_add(lnast->get_type(type_nid))) {
      saw_composite_port = true;
      // An INLINE tuple type on `self` would flatten it into dotted
      // leaves (`self.a`, `self.b`) and break the inliner's `has_self`
      // detection (io.inputs[0].name == "self"). Only named self types are
      // supported; reject with a clean error instead of mis-binding later.
      if (collect_is_ref && prefix.empty() && leaf_name == "self") {
        const auto msg = std::format("`self` cannot use an inline tuple type in `{}`", lnast->get_top_module_name());
        livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                           .code = "self-inline-type",
                                                           .category = "type",
                                                           .pass = "upass.ssa",
                                                           .message = msg,
                                                           .span = lnast->span_of(type_nid),
                                                           .hint = "declare the tuple as a named type and use `self:Name`"});
        throw std::runtime_error(msg);
      }
      const auto first = out.size();
      for (auto inner : lnast->children(type_nid)) {
        flatten_assign(inner, full, collect_is_ref, out, smin, smax);
      }
      inherit_default(full, rhs_nid, out, first);
      return;
    }

    bool is_ref = false;
    if (collect_is_ref && !rhs_nid.is_invalid() && Lnast_ntype::is_const(lnast->get_type(rhs_nid)) && lnast->get_name(rhs_nid) == "ref") {
      is_ref = true;
    }
    // Var-arg param: the default-value slot carries the `...`
    // sentinel (mirrors the `ref` marker above). Only meaningful on an input.
    bool is_vararg = false;
    if (collect_is_ref && !rhs_nid.is_invalid() && Lnast_ntype::is_const(lnast->get_type(rhs_nid)) && lnast->get_name(rhs_nid) == "...") {
      is_vararg = true;
    }
    // Input DEFAULT (`comb f(in1:u4, in2=3)`): the slot carries the
    // `__default` sentinel; the value itself is a body-prologue store. Records
    // io_meta.has_default so the comb inliner tolerates an omitted arg (and
    // skips the prologue when the arg is provided).
    bool has_default = false;
    if (collect_is_ref && !rhs_nid.is_invalid() && Lnast_ntype::is_const(lnast->get_type(rhs_nid)) && lnast->get_name(rhs_nid) == "__default") {
      has_default = true;
    }
    // A NAMED type annotation (`self:t1`, `x:Point`) arrives as a
    // `ref` type child (prp2lnast emit_type_expr). Record the typename so the
    // inliner's typed-self does-check can resolve the declared fields.
    std::string type_name;
    if (!type_nid.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(type_nid))) {
      type_name = std::string(lnast->get_name(type_nid));
    }
    auto ti = type_info_from(lnast, type_nid);
    // A NAMED port type -- a scalar alias (`type Elem_T = u4`, `pk.Byte`) or a
    // tuple type (`type Req_t = (…)`) -- is harvested HERE from the raw `ref`:
    // without it the port harvested width-less (`input signed a`, one SIGNED
    // bit) and a tuple port stayed ONE leaf whose field reads resolved to nil.
    // A tuple type flattens exactly like its inline spelling; a named `self`
    // stays whole (the inliner's has_self/does-check needs it). A generic stays
    // for the specializer.
    const auto& gens = lnast->get_generics();
    if (ti.kind == Io_kind::none && !type_name.empty() && std::find(gens.begin(), gens.end(), type_name) == gens.end()) {
      const bool keep_whole = collect_is_ref && prefix.empty() && leaf_name == "self";
      const auto before = out.size();
      std::string why;
      if (expand_named_type(lnast, type_name, full, !keep_whole, out, smin, smax, ti, 0, why) && ti.kind == Io_kind::none && out.size() != before) {
        inherit_default(full, rhs_nid, out, before);
        return;  // the tuple's leaves replace the port
      }
      if (!why.empty()) {
        // Without this the port would harvest width-less (`input signed a`).
        livehd::diag::sink().emit(
            livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                     .code = "unknown-type",
                                     .category = "type",
                                     .pass = "upass.ssa",
                                     .message = std::format("port `{}` of `{}`: {}", full, lnast->get_top_module_name(), why),
                                     .span = lnast->span_of(type_nid).is_null() ? lnast->span_of_nearest(assign_nid) : lnast->span_of(type_nid),
                                     .hint = "import a `pub type` of that unit, or declare the type here; a port type needs a width (an integer, "
                                             "a tuple of typed fields, or an enum without payloads)"});
        throw std::runtime_error(why);
      }
    }
    if (!type_nid.is_invalid() && Lnast_ntype::is_comp_type_array(lnast->get_type(type_nid))) {
      // A record has no implicit bit order. Expose each fixed lane as
      // a subtree of the same named ABI used for a nested record. Retain
      // unresolved dimensions in the structural IO until specialization.
      const auto elem = lnast->get_first_child(type_nid);
      const auto dim = upass::array_level_dim(*lnast, type_nid);
      if (elem.is_valid() && dim.is_valid() && Lnast_ntype::is_const(lnast->get_type(dim))) {
        const auto n = upass::array_dim_lanes(lnast->get_name(dim));
        if (n && *n > 0) {
          const auto before = out.size();
          const auto first = full + ".0";
          if (Lnast_ntype::is_tuple_add(lnast->get_type(elem))) {
            for (auto inner : lnast->children(elem)) {
              flatten_assign(inner, first, collect_is_ref, out, smin, smax);
            }
            saw_composite_port = true;
          } else if (Lnast_ntype::is_ref(lnast->get_type(elem))) {
            const std::string element(lnast->get_name(elem));
            if (std::ranges::find(gens, element) == gens.end()) {
              std::string why;
              Type_info lane;
              if (!expand_named_type(lnast, element, first, true, out, smin, smax, lane, 0, why)) {
                out.resize(before);
              } else if (out.size() == before && lane.kind != Io_kind::none) {
                // A scalar alias contributes no record leaves. Preserve its
                // signed lane view and the checked packed width in io_meta.
                ti = type_info_from(lnast, type_nid, &lane);
              }
            }
          }
          if (out.size() > before) {
            replicate_lanes(lnast, assign_nid, full, *n, out, before);
            inherit_default(full, rhs_nid, out, before);
            return;
          }
        }
      }
      array_type.insert_or_assign(full, Array_type_source{lnast, type_nid});
    }
    if (ti.bits == 0 && array_type.contains(full)) {
      // Outside a template nothing folds a port's shape later: a dimension
      // that is no extent here would otherwise harvest a width-less port
      // (`input signed v`, one bit) and silently drop every lane.
      for (auto lvl = type_nid; !lnast->is_template() && Lnast_ntype::is_comp_type_array(lnast->get_type(lvl));) {
        const auto elem = lnast->get_first_child(lvl);
        const auto dim = elem.is_invalid() ? elem : lnast->get_sibling_next(elem);
        if (!dim.is_invalid() && !(Lnast_ntype::is_const(lnast->get_type(dim)) && upass::array_dim_lanes(lnast->get_name(dim)))) {
          const auto msg = std::format("the dimension of array port `{}` of `{}` is not a compile-time constant", full, lnast->get_top_module_name());
          livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                             .code = "array-port-dim-not-comptime",
                                                             .category = "type",
                                                             .pass = "upass.ssa",
                                                             .message = msg,
                                                             .span = lnast->span_of_nearest(assign_nid),
                                                             .hint
                                                             = "size a port with a literal, a `comptime const`, or an expression over the lambda's generic "
                                                               "parameters (`[N+1]`)"});
          throw std::runtime_error(msg);
        }
        if (elem.is_invalid()) {
          break;
        }
        lvl = elem;
      }
    }
    if (collect_is_ref && rhs_nid.is_valid() && !(Lnast_ntype::is_const(lnast->get_type(rhs_nid)) && lnast->get_name(rhs_nid) == "nil")) {
      input_slots.emplace(full, rhs_nid);
    }
    out.push_back({full, ti.bits, ti.is_signed, is_ref, is_vararg, ti.kind, smin, smax, std::move(type_name)});
    out.back().array_size = ti.array_size;
    out.back().elem_bits = ti.elem_bits;
    out.back().elem_signed = ti.elem_signed;
    out.back().elem_bool = ti.elem_bool;
    out.back().inner_dims = ti.inner_dims;
    out.back().has_range = ti.has_range;
    out.back().range_min = ti.range_min;
    out.back().range_max = ti.range_max;
    out.back().wide_range_min = std::move(ti.wide_range_min);
    out.back().wide_range_max = std::move(ti.wide_range_max);
    out.back().has_default = has_default;
    out.back().bound_max_text = ti.bound_max_text;
    out.back().bound_min_text = ti.bound_min_text;
    out.back().sig = ti.sig;
  };

  if (!in_tup_nid.is_invalid()) {
    for (auto entry : lnast->children(in_tup_nid)) {
      flatten_assign(entry, std::string{}, /*collect_is_ref=*/true, flat_inputs, 0, 0);
    }
  }
  if (!out_tup_nid.is_invalid()) {
    for (auto entry : lnast->children(out_tup_nid)) {
      flatten_assign(entry, std::string{}, /*collect_is_ref=*/false, flat_outputs, 0, 0);
    }
  }
  restore_array_view(flat_inputs);
  restore_array_view(flat_outputs);
  // Clocks and resets bind by TYPE (`Clock`/`Reset`, docs 07-typesystem). A
  // unit read from Verilog has no such types: stamp the class so every binding
  // rule downstream reads one field. A 1-bit input that clocks a register or a
  // memory (a `clock_pin`/`__store_clock_pin` the reader emits, ruling 80: the
  // use, never the name, makes a Verilog clock) is a clock; otherwise the
  // reader's naming convention (clk/clock, reset/rst/reset_n/rst_n) decides.
  // The port keeps its integer kind (Verilog has no Bool either).
  if (lnast->is_verilog_origin()) {
    const auto clocking = upass::io_port::clock_nets(*lnast, lnast->get_root());
    for (auto& f : flat_inputs) {
      const bool one_bit = f.array_size == 0 && (f.kind == Io_kind::boolean || f.bits <= 1);
      if (f.sig != Io_sig::none || !one_bit) {
        continue;
      }
      if (clocking.contains(f.name) || upass::io_port::verilog_clock_name(f.name)) {
        f.sig = Io_sig::clock;
      } else if (upass::io_port::verilog_reset_name(f.name)) {
        f.sig = Io_sig::reset;
      }
    }
  }
  if (!release_pair_site.empty()) {
    check_release_pairs(*lnast, flat_inputs, flat_outputs, release_pair_site);
  }
  meta.invalidate_index();
  meta.inputs = flat_inputs;
  meta.outputs = flat_outputs;

  // ── Build staging tree with SSA renaming ─────────────────────────────────
  auto staging_body = lnast->forest()->create_tree_temp(std::format("ssa-{}", lnast->get_top_module_name()));
  auto staging = std::make_shared<Lnast>(staging_body, lnast->get_top_module_name());
  auto new_root = staging->set_root(Lnast_ntype::create_top());
  // Module anchor: replace_body swaps the whole tree — re-stamp the
  // unit-declaration id (func_extract put it on the source root; the id
  // lives in `lnast`'s locator, which survives replace_body).
  if (const auto id = lnast->get_srcid(lnast->get_root()); id != hhds::SourceId_invalid) {
    staging->set_srcid(new_root, id);
  }

  // Re-emit the io node with flattened leaf entries (no nested tuple_add
  // type subtree). Width/signedness for each entry come from io_meta.
  auto new_io = staging->add_child(new_root, Lnast_ntype::create_io());
  auto emit_section = [&](const std::vector<Flat_field>& fields, bool is_input) {
    auto tup = staging->add_child(new_io, Lnast_ntype::create_tuple_add());
    for (const auto& f : fields) {
      auto a = staging->add_child(tup, Lnast_ntype::create_store());
      staging->add_child(a, Lnast_node::create_ref(f.name));
      // Specialization reads the rebuilt tree. Keep the actual default
      // (literal, expression reference or comb sentinel) and parameter mode.
      if (const auto slot = input_slots.find(f.name); is_input && slot != input_slots.end()) {
        copy_subtree(lnast, slot->second, staging, a);
      } else {
        staging->add_child(a, Lnast_node::create_const("nil"));
      }
      if (!lnast->is_verilog_origin() && f.sig != Io_sig::none) {
        // Specialization clones the structural IO tree, not its old io_meta.
        // Keep signal classes there so a Clock cannot become an untyped port.
        staging->add_child(a, f.sig == Io_sig::clock   ? Lnast_ntype::create_prim_type_clock()
                              : f.sig == Io_sig::clear ? Lnast_ntype::create_prim_type_clear()
                                                       : Lnast_ntype::create_prim_type_reset());
      } else if (f.kind == Io_kind::boolean) {
        staging->add_child(a, Lnast_ntype::create_prim_type_bool());
      } else if (const auto ait = array_type.find(f.name); ait != array_type.end()) {
        // A specialization clones this IO tree. Preserve the array element
        // type and lane count even when its packed width is already known.
        copy_subtree(ait->second.unit, ait->second.node, staging, a);
      } else if (f.bits > 0) {
        // Re-emit the canonical prim_type_int(max,min): the flat field's exact
        // bounds (`Unsigned(max=4)`), else those of its (bits, signed).
        const Dlop max = f.has_range ? *Dlop::create_integer(f.range_max) : f.wide_range_max.value_or(upass::max_from_bits(f.bits, f.is_signed));
        const Dlop min = f.has_range ? *Dlop::create_integer(f.range_min) : f.wide_range_min.value_or(upass::min_from_bits(f.bits, f.is_signed));
        auto ty = staging->add_child(a, Lnast_ntype::create_prim_type_int());
        staging->add_child(ty, Lnast_node::create_const(std::string(max.to_pyrope())));
        staging->add_child(ty, Lnast_node::create_const(std::string(min.to_pyrope())));
      } else if (f.has_deferred_bound()) {
        // keep the deferred shape through an SSA
        // rebuild so the specializer's in-place patch
        // (clone_template_specialized) still finds the ref leaves.
        auto leaf = [](const std::string& txt) {
          const bool lit = txt.empty() || txt == "nil" || txt.front() == '-' || std::isdigit(static_cast<unsigned char>(txt.front())) != 0;
          return lit ? Lnast_node::create_const(txt.empty() ? "nil" : txt) : Lnast_node::create_ref(txt);
        };
        auto ty = staging->add_child(a, Lnast_ntype::create_prim_type_int());
        staging->add_child(ty, leaf(f.bound_max_text));
        staging->add_child(ty, leaf(f.bound_min_text));
      } else if (!f.type_name.empty() && std::ranges::find(lnast->get_generics(), f.type_name) != lnast->get_generics().end()) {
        // A port typed by a type-valued generic (`din:T`) keeps its `ref T`:
        // the specializer substitutes it, and a tuple binding expands it into
        // the field leaves (a streamed `fluid` template lost it here, so
        // `f<T=Pair>` made an untyped `din`, CL2 g).
        staging->add_child(a, Lnast_node::create_ref(f.type_name));
      }
      // Re-emit the trailing stages(min,max) annotation so the
      // post-SSA io tree keeps the pipe contract visible (the LN pipe upass
      // and lnast_to_slop read io_meta, but the dump stays source-of-truth).
      // A mod re-emits EVERY output's slot: `@[0]` (0,0) is a real check the
      // LG checker must see, and the `@[]` opt-out (-1) re-emits as `nil` so
      // tolg skips the pending record.
      if (const auto dit = deferred_stage_refs.find(f.name); !is_input && dit != deferred_stage_refs.end()) {
        auto leaf = [](const std::string& txt) {
          const bool lit = txt.empty() || txt == "nil" || std::isdigit(static_cast<unsigned char>(txt.front())) != 0;
          return lit ? Lnast_node::create_const(txt.empty() ? "nil" : txt) : Lnast_node::create_ref(txt);
        };
        auto st = staging->add_child(a, Lnast_ntype::create_stages());
        staging->add_child(st, leaf(dit->second.first));
        staging->add_child(st, leaf(dit->second.second));
      } else if (!is_input && (f.stages_min > 0 || lnast->get_lambda_kind() == "mod")) {
        auto st = staging->add_child(a, Lnast_ntype::create_stages());
        staging->add_child(st, Lnast_node::create_const(f.stages_min < 0 ? "nil" : std::to_string(f.stages_min)));
        staging->add_child(st, Lnast_node::create_const(f.stages_max < 0 ? "nil" : std::to_string(f.stages_max)));
      }
      if (!f.drive.empty()) {
        staging->add_port_attr(a, f.name, "drive", f.drive);
      }
      if (!f.pad.empty()) {
        staging->add_port_attr(a, f.name, "pad", f.pad);
      }
    }
  };
  emit_section(flat_inputs, /*is_input=*/true);
  emit_section(flat_outputs, /*is_input=*/false);

  // ── name-case-collision lint ────────────────────────────────────────────
  // LiveHD/Pyrope names are CASE-SENSITIVE. Two VALUE variables (or a variable
  // and an IO port) whose names differ ONLY in letter case used to alias under
  // the old case-insensitive policy; now they are distinct. Warn once per
  // colliding name so a program that silently relied on the fold gets flagged
  // rather than changing meaning. Type/enum/func names live in a separate
  // namespace (they never aliased a value var), so they are excluded. Runs on
  // the ORIGINAL (pre-SSA-rename) body.
  {
    auto base_of = [](std::string_view n) -> std::string_view {
      const auto dot = n.find('.');
      return dot == std::string_view::npos ? n : n.substr(0, dot);
    };

    // Names bound as a comptime entity — `declare/attr_set(name, …, mode)` with
    // a non-value mode (`type`/`enum`/`fun`, not mut/const/reg/stage). `enum E`
    // and a value `const e` are NOT a collision (different namespaces).
    absl::flat_hash_set<std::string> type_names;
    std::function<void(const Lnast_nid&)> collect_types = [&](const Lnast_nid& nid) {
      const auto t = lnast->get_type(nid);
      if (Lnast_ntype::is_declare(t) || Lnast_ntype::is_attr_set(t)) {
        auto c0 = lnast->get_first_child(nid);
        if (!c0.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(c0))) {
          auto c1 = lnast->get_sibling_next(c0);
          auto c2 = c1.is_invalid() ? c1 : lnast->get_sibling_next(c1);
          if (!c2.is_invalid() && (Lnast_ntype::is_declare(t) || lnast->get_name(c1) == "type")) {
            const auto mode = lnast->get_name(c2);
            if (mode != "mut" && mode != "const" && mode != "reg" && mode != "stage") {
              type_names.insert(std::string(base_of(lnast->get_name(c0))));
            }
          }
        }
      }
      for (auto c : lnast->children(nid)) {
        collect_types(c);
      }
    };
    collect_types(stmts_nid);

    absl::flat_hash_map<std::string, std::string> first_spelling;  // folded base → first spelling
    absl::flat_hash_set<std::string> warned;                       // folds already reported

    auto note = [&](std::string_view name, const Lnast_nid& at) {
      const auto base = base_of(name);
      if (base.empty() || !is_user_var(base) || type_names.contains(base)) {
        return;
      }
      auto fold = str_tools::ascii_fold(base);
      const auto& kept = first_spelling.try_emplace(fold, base).first->second;
      if (kept == base || warned.contains(fold)) {
        return;  // identical spelling, or already reported this fold
      }
      warned.insert(fold);
      const auto msg = std::format(
          "variables `{}` and `{}` differ only in letter case; "
          "Pyrope is case sensitive, but this feels wrong",
          kept, base);
      livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::warning,
                                                         .code = "name-case-collision",
                                                         .category = "name",
                                                         .pass = "upass.ssa",
                                                         .message = msg,
                                                         .span = lnast->span_of_nearest(at),  // IO-seed anchor (io_nid) may lack a srcid; walk up to one
                                                         .hint = "rename one of them if they were meant to be the same variable"});
    };

    // Seed with IO port base names: an input `Foo` and a local `foo` used to
    // alias.
    for (const auto& f : flat_inputs) {
      note(f.name, io_nid);
    }
    for (const auto& f : flat_outputs) {
      note(f.name, io_nid);
    }
    // Every assignment target in the body (the LHS is the first child of a
    // dest-carrying statement; reads on the RHS are not inspected). The span
    // anchor is the STATEMENT node — a `ref` LHS carries no srcid of its own.
    std::function<void(const Lnast_nid&)> scan_collisions = [&](const Lnast_nid& nid) {
      if (stmt_has_dest(lnast->get_type(nid))) {
        auto lhs = lnast->get_first_child(nid);
        if (!lhs.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(lhs))) {
          note(lnast->get_name(lhs), nid);
        }
      }
      for (auto c : lnast->children(nid)) {
        scan_collisions(c);
      }
    };
    scan_collisions(stmts_nid);
  }

  auto new_stmts = staging->add_child(new_root, Lnast_ntype::create_stmts());

  // SSA rename state (straight-line scope only; branches copied verbatim).
  // absl::flat_hash_map<std::string, …> supports heterogeneous string_view
  // lookup — the hot inner loop walks 1M+ refs and reads these via views,
  // never paying for a std::string temporary on the read path.
  absl::flat_hash_map<std::string, std::string> rename_map;  // base → current SSA name
  absl::flat_hash_map<std::string, int> ssa_count;           // version counter
  absl::flat_hash_set<std::string> seen_lhs;                 // first-seen tracker

  // Reg-declared names are NEVER SSA-versioned: every read of a reg
  // sees the flop's q (Verilog `<=` semantics) regardless of program order,
  // and every store is a next-state din write to the SAME flop. Versioning
  // them would split the din writes off the declared name (a dangling flop)
  // and rewrite q reads to the comb value.
  //
  // A `wire` (single-driver combinational net) is treated the same:
  // its reads are position-independent (every read sees the one resolved
  // driver, even before it appears textually), so it must NOT be versioned
  // either — a read before the driver must stay on the base name, not bind to a
  // `nil` earlier version. tolg resolves the base name to the buffered net.
  absl::flat_hash_set<std::string> reg_names;
  absl::flat_hash_set<std::string> reg_only_names;  // true `reg` (NOT `wire`) — for set_mask din threading
                                                    // below
  // A generic module can already contain field projections from an
  // earlier SSA walk. Specializing an array then adds more projections.
  // Keep their temporary names disjoint, even when the first store in
  // source order is the last one whose shape becomes known.
  absl::flat_hash_set<std::string> prior_projections;
  const auto next_projection = [&](std::string_view prefix, int& seq) {
    std::string name;
    do {
      name = absl::StrCat(prefix, seq++);
    } while (prior_projections.contains(name));
    return name;
  };
  for (const auto& nid : lnast->depth_preorder(lnast->get_root())) {
    if (nid.is_valid() && Lnast_ntype::is_ref(lnast->get_type(nid))) {
      const auto name = lnast->get_name(nid);
      if (name.starts_with("%ws_") || name.starts_with("%aws_")) {
        prior_projections.emplace(name);
      }
      continue;
    }
    if (nid.is_invalid() || !Lnast_ntype::is_declare(lnast->get_type(nid))) {
      continue;
    }
    auto c0 = lnast->get_first_child(nid);
    if (c0.is_invalid()) {
      continue;
    }
    auto c1 = c0.is_invalid() ? c0 : lnast->get_sibling_next(c0);
    auto c2 = c1.is_invalid() ? c1 : lnast->get_sibling_next(c1);
    if (c2.is_invalid() || !Lnast_ntype::is_const(lnast->get_type(c2))) {
      continue;
    }
    auto mode = lnast->get_name(c2);
    const bool is_reg = (mode == "reg" || mode.starts_with("reg "));
    const bool is_wire = (mode == "wire" || mode.starts_with("wire "));
    if (is_reg || is_wire) {
      reg_names.emplace(lnast->get_name(c0));
    }
    if (is_reg) {
      reg_only_names.emplace(lnast->get_name(c0));
    }
  }

  // ── Reg partial-write (set_mask RMW) din threading ─────────────────────────
  // `reg x; x#[lo..=hi] = a; x#[lo2..=hi2] = b` lowers (in prp2lnast) to a
  // chain of read-modify-writes:
  //   set_mask(___x_0, x, mask0, a) ; store(x, ___x_0)
  //   set_mask(___x_1, x, mask1, b) ; store(x, ___x_1)
  // Because reg names are NEVER SSA-versioned (every read is the flop q — see
  // above), the SECOND set_mask re-reads q instead of the accumulating
  // next-state ___x_0, so only the LAST partial write survives and every
  // earlier one is silently dropped (a `mut` dodges this via SSA versioning).
  // Fix it by threading the chain by hand on the SOURCE tree (before the
  // staging rebuild, so the verbatim branch copy below inherits it): rewrite
  // each SUBSEQUENT set_mask's BASE operand (child 1) from the reg name to the
  // prior partial-write temp. The FIRST partial write keeps the reg name (= q,
  // the hold value for the bits it does not write); plain reads `r = x` are
  // left alone and still read q. Only true `reg`s participate — a `wire` is a
  // single-driver net handled differently. A branch body inherits a COPY of the
  // pre-branch din (so a conditional partial write still composes with the
  // straight-line ones), and after a branch the reg's next-state is a mux, so
  // its pending temp is dropped (subsequent set_masks fall back to q — the
  // prior behavior, no regression).
  if (!reg_only_names.empty()) {
    auto is_temp_ref = [&](const Lnast_nid& nid) { return Lnast_ntype::is_ref(lnast->get_type(nid)) && !is_user_var(lnast->get_name(nid)); };
    // Reg names a subtree (re)writes via a 2-child store or an in-place set_mask, recursively.
    std::function<void(const Lnast_nid&, absl::flat_hash_set<std::string>&)> collect_reg_writes
        = [&](const Lnast_nid& sub, absl::flat_hash_set<std::string>& out) {
            for (auto c : lnast->children(sub)) {
              if (Lnast_ntype::is_store(lnast->get_type(c)) || Lnast_ntype::is_set_mask(lnast->get_type(c))) {
                auto d0 = lnast->get_first_child(c);
                if (!d0.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(d0)) && reg_only_names.contains(lnast->get_name(d0))) {
                  out.emplace(lnast->get_name(d0));
                }
              }
              collect_reg_writes(c, out);
            }
          };
    std::function<void(const Lnast_nid&, absl::flat_hash_map<std::string, std::string>&)> thread_stmts
        = [&](const Lnast_nid& sblk, absl::flat_hash_map<std::string, std::string>& pending) {
            for (auto c : lnast->children(sblk)) {
              const auto ct = lnast->get_type(c);
              if (Lnast_ntype::is_set_mask(ct)) {
                // children: result, base, mask, value — rewrite base when it
                // reads a reg that already has an in-flight next-state temp
                // this scope.
                auto res = lnast->get_first_child(c);
                auto base = res.is_invalid() ? res : lnast->get_sibling_next(res);
                if (!base.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(base))) {
                  auto bn = lnast->get_name(base);
                  if (reg_only_names.contains(bn)) {
                    if (auto it = pending.find(bn); it != pending.end()) {
                      lnast->set_name(base, it->second);
                    }
                  }
                }
                // An IN-PLACE set_mask (result is the reg itself, the slang
                // reader's dynamic part-select shape) moves the reg's
                // next-state past the recorded temp. Drop it so a later
                // set_mask keeps the reg base, which tolg resolves to the
                // current pending D; else it would re-read the stale temp
                // and silently drop this write.
                if (!res.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(res))) {
                  auto rn = lnast->get_name(res);
                  if (reg_only_names.contains(rn)) {
                    pending.erase(rn);
                  }
                }
              } else if (Lnast_ntype::is_store(ct)) {
                // 2-child store to a reg whose value is a temp → record the
                // din so the NEXT set_mask chains off it. Any other store
                // shape (const / user-var value, a tuple_set) drops the chain
                // (reads fall to q).
                auto d0 = lnast->get_first_child(c);
                auto d1 = d0.is_invalid() ? d0 : lnast->get_sibling_next(d0);
                auto d2 = d1.is_invalid() ? d1 : lnast->get_sibling_next(d1);
                if (!d0.is_invalid() && d2.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(d0))) {
                  auto nm = lnast->get_name(d0);
                  if (reg_only_names.contains(nm)) {
                    if (!d1.is_invalid() && is_temp_ref(d1)) {
                      pending[std::string(nm)] = std::string(lnast->get_name(d1));
                    } else {
                      pending.erase(nm);
                    }
                  }
                }
              } else if (Lnast_ntype::is_if_like(ct) || Lnast_ntype::is_for(ct) || Lnast_ntype::is_while(ct) || Lnast_ntype::is_tick(ct)) {
                absl::flat_hash_set<std::string> rw;
                collect_reg_writes(c, rw);
                for (auto sub : lnast->children(c)) {
                  if (Lnast_ntype::is_stmts(lnast->get_type(sub))) {
                    absl::flat_hash_map<std::string, std::string> branch_pending;
                    if (!Lnast_ntype::is_for(ct) && !Lnast_ntype::is_while(ct) && !Lnast_ntype::is_tick(ct)) {
                      // Only names read in this arm can use incoming D. Copying
                      // every register for every small branch is quadratic on
                      // large generated modules such as Rob.
                      for (const auto& n : lnast->depth_preorder(sub)) {
                        if (Lnast_ntype::is_ref(lnast->get_type(n))) {
                          if (const auto it = pending.find(lnast->get_name(n)); it != pending.end()) {
                            branch_pending.try_emplace(it->first, it->second);
                          }
                        }
                      }
                    }
                    // Loops have their own temporary namespace: keep their
                    // incoming map empty so tolg resolves pending D by name.
                    thread_stmts(sub, branch_pending);
                  }
                }
                for (const auto& r : rw) {
                  pending.erase(r);  // post-branch the next-state is a mux,
                                     // not a single temp
                }
              } else if (Lnast_ntype::is_stmts(ct)) {
                thread_stmts(c,
                             pending);  // bare `{ }` block: unconditional continuation
              } else if (Lnast_ntype::is_func_def(ct)) {
                for (auto sub : lnast->children(c)) {
                  if (Lnast_ntype::is_stmts(lnast->get_type(sub))) {
                    absl::flat_hash_map<std::string, std::string> fresh;  // separate name scope
                    thread_stmts(sub, fresh);
                  }
                }
              }
            }
          };
    absl::flat_hash_map<std::string, std::string> top_pending;
    thread_stmts(stmts_nid, top_pending);
  }

  // Collect the BASE names that a branch subtree (re)writes — the scalar/wire
  // 2-child store/dp_assign dests, recursively (nested ifs included), skipping
  // regs and tuple-set stores. Used for the branch carry-in below.
  std::function<void(const Lnast_nid&, absl::flat_hash_set<std::string>&)> collect_branch_writes
      = [&](const Lnast_nid& sub, absl::flat_hash_set<std::string>& out) {
          for (auto c : lnast->children(sub)) {
            auto ct = lnast->get_type(c);
            if (stmt_has_dest(ct) && !Lnast_ntype::is_declare(ct)) {
              size_t nchild = 0;
              for (auto x : lnast->children(c)) {
                (void)x;
                ++nchild;
              }
              bool scalar_store = !Lnast_ntype::is_store(ct) || nchild <= 2;
              if (scalar_store) {
                auto d0 = lnast->get_first_child(c);
                if (!d0.is_invalid()) {
                  auto nm = lnast->get_name(d0);
                  if (is_user_var(nm) && !reg_names.contains(nm)) {
                    out.emplace(nm);
                  }
                }
              }
            }
            collect_branch_writes(c, out);  // recurse (nested stmts/ifs)
          }
        };

  // ── Tuple-typed PORT field-access flattening ───────────────────────────────
  // The io DECLARATION was just flattened into dotted leaves (`ar.x`, `p.q`)
  // above, but the body still talks to the WHOLE tuple port via `tuple_get`
  // (field read) and a ≥3-child field `store` (field write). Those have no
  // driver/sink once the port only exists as leaves. Rewrite them to the dotted
  // leaf names so a `comb/pipe/mod f(ar:(x,y)) -> (p:(q,r))` lowers EXACTLY
  // like its hand-flattened `f(ar.x, ar.y) -> (p.q, p.r)` twin — leaving no
  // `tuple_*` node that references a tuple port for tolg. Mirrors detuple's
  // struct reg/mem leaf rewrite (the runner's streaming detupler), but keyed on the io leaf
  // set.
  absl::flat_hash_set<std::string> port_in_leaf;   // full input leaf names ("ar.x")
  absl::flat_hash_set<std::string> port_out_leaf;  // full output leaf names ("p.q")
  absl::flat_hash_set<std::string> port_prefix;    // every proper prefix ("ar"; "p","p.q" for "p.q.a")
  auto register_port_leaf = [&](const std::string& nm, bool is_in) {
    if (nm.find('.') == std::string::npos) {
      return;  // scalar port — already a plain leaf, nothing to flatten
    }
    (is_in ? port_in_leaf : port_out_leaf).insert(nm);
    for (auto pos = nm.find('.'); pos != std::string::npos; pos = nm.find('.', pos + 1)) {
      port_prefix.insert(nm.substr(0, pos));
    }
  };
  for (const auto& f : flat_inputs) {
    register_port_leaf(f.name, /*is_in=*/true);
  }
  for (const auto& f : flat_outputs) {
    register_port_leaf(f.name, /*is_in=*/false);
  }
  // A dot in a port name is not, by itself, evidence of a tuple. Verilog-
  // origin units use already-flat scalar names such as `io_redirect.valid`;
  // only recursion through an actual tuple type requires body field rewrites.
  const bool has_tuple_ports = saw_composite_port;

  // The shared runner consumes STATIC field reads/writes against flattened
  // tuple-port leaves while it streams the body. Keep SSA's established whole-
  // tree rewrite only for uses that are not streamable yet: a whole-tuple
  // value, a dynamic field/index, or a write that does not resolve to an output
  // leaf. This is deliberately a conservative syntax check; a false negative
  // costs one legacy rebuild but cannot change semantics.
  bool needs_tuple_port_rewrite = false;
  std::string tuple_rewrite_reason;
  if (has_tuple_ports) {
    absl::flat_hash_map<std::string, std::string> stream_alias_path;
    for (const auto& nid : lnast->depth_preorder(stmts_nid)) {
      if (nid.is_invalid() || !Lnast_ntype::is_ref(lnast->get_type(nid))) {
        continue;
      }
      std::optional<std::string> base_path;
      if (port_prefix.contains(lnast->get_name(nid))) {
        base_path = std::string(lnast->get_name(nid));
      } else if (const auto it = stream_alias_path.find(lnast->get_name(nid)); it != stream_alias_path.end()) {
        base_path = it->second;
      } else {
        continue;
      }
      const auto parent = nid.parent();
      if (parent.is_invalid()) {
        needs_tuple_port_rewrite = true;
        tuple_rewrite_reason = std::format("{} has no parent", lnast->get_name(nid));
        break;
      }
      std::vector<Lnast_nid> kids;
      for (const auto& kid : lnast->children(parent)) {
        kids.push_back(kid);
      }
      auto same_nid = [](const Lnast_nid& a, const Lnast_nid& b) { return a.get_class_index() == b.get_class_index(); };
      bool streamable = false;
      const auto grandparent = parent.parent();
      if (Lnast_ntype::is_store(lnast->get_type(parent)) && !kids.empty() && same_nid(nid, kids[0]) && grandparent.is_valid()
          && (Lnast_ntype::is_func_call(lnast->get_type(grandparent)) || Lnast_ntype::is_tuple_add(lnast->get_type(grandparent)))) {
        // Named call-argument / tuple-literal FIELD LABEL. A formal or field
        // can legitimately have the same spelling as a tuple port (`io_redirect`);
        // it is syntax, not a read or write of that port.
        streamable = true;
      } else if (Lnast_ntype::is_tuple_get(lnast->get_type(parent)) && kids.size() >= 3 && same_nid(nid, kids[1])) {
        std::string path(*base_path);
        bool static_path = true;
        for (size_t i = 2; i < kids.size(); ++i) {
          if (!Lnast_ntype::is_const(lnast->get_type(kids[i]))) {
            static_path = false;
            break;
          }
          path.push_back('.');
          path.append(lnast->get_name(kids[i]));
        }
        streamable = static_path && (port_prefix.contains(path) || port_in_leaf.contains(path) || port_out_leaf.contains(path));
        if (streamable && port_prefix.contains(path) && Lnast_ntype::is_ref(lnast->get_type(kids[0]))) {
          stream_alias_path.insert_or_assign(std::string(lnast->get_name(kids[0])), std::move(path));
        }
      } else if (Lnast_ntype::is_store(lnast->get_type(parent)) && kids.size() == 2 && same_nid(nid, kids[1]) && Lnast_ntype::is_ref(lnast->get_type(kids[0]))
                 && Lnast::is_tmp(lnast->get_name(kids[0]))) {
        // Parser carrier for a dotted access chain: tmp = whole-port. The
        // runner records the alias without emitting a tuple-valued store.
        stream_alias_path.insert_or_assign(std::string(lnast->get_name(kids[0])), *base_path);
        streamable = true;
      } else if (Lnast_ntype::is_store(lnast->get_type(parent)) && kids.size() >= 3 && same_nid(nid, kids[0])) {
        std::string path(*base_path);
        bool static_path = true;
        for (size_t i = 1; i + 1 < kids.size(); ++i) {
          if (!Lnast_ntype::is_const(lnast->get_type(kids[i]))) {
            static_path = false;
            break;
          }
          path.push_back('.');
          path.append(lnast->get_name(kids[i]));
        }
        streamable = static_path && port_out_leaf.contains(path);
      }
      if (!streamable) {
        needs_tuple_port_rewrite = true;
        size_t ref_pos = 0;
        while (ref_pos < kids.size() && !same_nid(nid, kids[ref_pos])) {
          ++ref_pos;
        }
        tuple_rewrite_reason
            = std::format("{} child {}/{} under {}", lnast->get_name(nid), ref_pos, kids.size(), Lnast_ntype::debug_name(lnast->get_type(parent)));
        for (const auto& kid : kids) {
          std::format_to(std::back_inserter(tuple_rewrite_reason), " {}:{}", Lnast_ntype::debug_name(lnast->get_type(kid)), lnast->get_name(kid));
        }
        break;
      }
    }
  }

  // ── Already-canonical fast path ──────────────────────────────────────────
  //
  // A large generated unit (Slang/v2prp is the important case) commonly
  // arrives with one definition per scalar name, scalar ports, and no stale
  // private SSA suffixes.  The old implementation still rebuilt every node
  // into a second HHDS tree merely to reproduce the same body.  pass.upass then
  // immediately walked that copy and built the real output tree, so this was a
  // pure O(nodes) allocation/copy pass and briefly kept an extra full body
  // alive.
  //
  // Keep the parser/extractor tree as the read-only source in that case.  All
  // work that does not require a replacement has already happened above:
  // io_meta harvest, case-collision diagnostics, and reg partial-write
  // threading.  The runner understands the original io node (and canonicalizes
  // imported scalar type slots while emitting), while tolg takes the flattened
  // ABI from io_meta.  A replacement remains mandatory when:
  //   * a stale SSA name must be re-minted,
  //   * tuple ports need structural field rewrites, or
  //   * a non-state scalar has more than one definition and therefore needs
  //     versioning/read remapping.
  //
  // Count only destination-bearing scalar statements, mirroring process_child
  // below.  Declarations are not value definitions; tuple-set stores mutate a
  // bundle; reg/wire names deliberately retain one stable identity; compiler
  // temporaries are already unique.  The scan is conservative across control
  // scopes: a false positive only selects the established rebuilding path.
  bool requires_ssa_rebuild = has_stale_ssa || needs_tuple_port_rewrite || !default_fields.empty();
  bool use_stream_ssa = false;
  absl::flat_hash_set<std::string> stream_ssa_names;
  absl::flat_hash_set<std::string> output_names;
  for (const auto& output : flat_outputs) {
    output_names.emplace(output.name);
  }
  std::string repeated_definition;
  if (!requires_ssa_rebuild) {
    absl::flat_hash_map<std::string, bool> defined;  // name -> every def so far is a plain 2-child store
    // Match process_child's straight-line domain: recurse through bare
    // unconditional stmts blocks, but do not count writes inside if/loop/tick
    // scopes. Those subtrees are copied branch-aware yet deliberately not
    // versioned by the established transformer. Counting them globally made a
    // generated SSA-shaped module look multiply defined solely because the
    // same destination appeared in mutually exclusive arms.
    std::function<void(const Lnast_nid&)> scan_straight_line = [&](const Lnast_nid& block) {
      for (const auto& nid : lnast->children(block)) {
        if (requires_ssa_rebuild) {
          return;
        }
        const auto t = lnast->get_type(nid);
        if (Lnast_ntype::is_stmts(t)) {
          scan_straight_line(nid);
          continue;
        }
        if (!stmt_has_dest(t) || Lnast_ntype::is_declare(t)) {
          continue;
        }
        if (Lnast_ntype::is_store(t)) {
          std::size_t nchild = 0;
          for (const auto& unused : lnast->children(nid)) {
            (void)unused;
            if (++nchild > 2) {
              break;
            }
          }
          if (nchild > 2) {
            continue;  // tuple/array field mutation, not a scalar definition
          }
        }
        const auto lhs = lnast->get_first_child(nid);
        if (lhs.is_invalid() || !Lnast_ntype::is_ref(lnast->get_type(lhs))) {
          continue;
        }
        const std::string_view name = lnast->get_name(lhs);
        if (!is_user_var(name) || reg_names.contains(name)) {
          continue;
        }
        const bool plain_store = Lnast_ntype::is_store(t);
        const auto [def_it, first_d] = defined.try_emplace(std::string(name), plain_store);
        if (!first_d) {
          if (repeated_definition.empty()) {
            repeated_definition.assign(name);
          }
          // Slang/v2prp output is already scalar and uses globally unique
          // control-flow temporaries. Its rare repeated user name is a
          // straight-line declaration/poison overwrite, which the shared
          // runner can version while streaming. The gate is a SCOPE heuristic,
          // not what makes streaming exact: the guards here and below (plain
          // stores, no output, no write under control) are, for any origin.
          // It admits every `::[timecheck=false]` unit (is_timecheck_off: a
          // slang unit, its v2prp re-read -- which no longer carries
          // verilog_origin -- and hand-written Pyrope carrying the attribute);
          // other Pyrope keeps the established transformer until branch phi
          // insertion migrates.
          // A repeated output needs a final-version commit back to the stable
          // port name. The current linear streaming path would otherwise keep
          // the poison first definition as the DCE root and discard the real
          // `o___ssa_1` definition.
          if (output_names.contains(std::string(name))) {
            requires_ssa_rebuild = true;
            return;
          }
          // The runner registers stream-SSA versions only at STORE dispatch
          // (note_stream_ssa_definition). A repeated destination reached
          // through any other dest-bearing node would keep both drivers on
          // the raw name — force the branch-aware rebuild for those.
          if (allow_stream_ssa && lnast->is_timecheck_off() && plain_store && def_it->second) {
            use_stream_ssa = true;
            stream_ssa_names.emplace(name);
          } else {
            requires_ssa_rebuild = true;
            return;
          }
        }
      }
    };
    scan_straight_line(stmts_nid);

    // The fused runner carries one linear version map. A selected name that
    // is also assigned below runtime control needs path-local versions and a
    // join phi/mux; advancing the linear map while visiting one arm makes a
    // later arm's uses dangle. Keep those units on the established
    // branch-aware transformer until phi insertion moves into the runner.
    if (!requires_ssa_rebuild && !stream_ssa_names.empty()) {
      std::function<void(const Lnast_nid&, bool)> find_controlled_selected_write;
      find_controlled_selected_write = [&](const Lnast_nid& parent, bool under_control) {
        for (const auto& nid : lnast->children(parent)) {
          if (requires_ssa_rebuild) {
            return;
          }
          const auto t = lnast->get_type(nid);
          if (under_control && stmt_has_dest(t) && !Lnast_ntype::is_declare(t)) {
            const auto lhs = lnast->get_first_child(nid);
            if (!lhs.is_invalid() && Lnast_ntype::is_ref(lnast->get_type(lhs)) && stream_ssa_names.contains(std::string(lnast->get_name(lhs)))) {
              requires_ssa_rebuild = true;
              return;
            }
          }
          const bool child_control
              = under_control || Lnast_ntype::is_if_like(t) || Lnast_ntype::is_for(t) || Lnast_ntype::is_while(t) || Lnast_ntype::is_tick(t);
          find_controlled_selected_write(nid, child_control);
        }
      };
      find_controlled_selected_write(stmts_nid, false);
    }
  }
  if (!requires_ssa_rebuild && use_stream_ssa) {
    lnast->set_stream_ssa(true);
    lnast->set_stream_ssa_names(std::move(stream_ssa_names));
  }
  if (livehd::debug::env<"LHD_UPASS_STATS">() != nullptr) {
    std::print(stderr,
               "uPass stats [ssa]: unit={} rebuild={} stream={} origin={} stale={} composite_ports={} tuple_port_rewrite={} "
               "tuple_reason={} repeated={}\n",
               lnast->get_top_module_name(), requires_ssa_rebuild, lnast->needs_stream_ssa(), lnast->is_verilog_origin(), has_stale_ssa, has_tuple_ports,
               needs_tuple_port_rewrite, tuple_rewrite_reason.empty() ? "-" : tuple_rewrite_reason, repeated_definition.empty() ? "-" : repeated_definition);
  }
  if (!requires_ssa_rebuild) {
    return;
  }

  // A temp that aliases a (possibly interior) tuple-port path. A nested read
  // `ar.x.a` lowers to a chain `t1 = ar['x']` (interior) ; `t2 = t1['a']`
  // (leaf): the first records t1 -> "ar.x" and emits nothing; the second
  // resolves through it to the leaf "ar.x.a".
  absl::flat_hash_map<std::string, std::string> tget_alias;

  // A whole-tuple write to a tuple OUTPUT port driven CONDITIONALLY
  // (`p = if c { (first=1,..) } else { (first=3,..) }`) lowers as: each arm
  // writes a whole-tuple temp (`___p0 = ___pN`), then a post-if
  // `store(p,___p0)`. A whole-tuple copy carries no per-field driver, so the
  // arm writes cannot be muxed per leaf. Pre-scan maps the post-if
  // whole-store's source temp -> its port prefix; the in-arm whole-tuple copy
  // is then distributed per output leaf
  // (`p.first = ___pN.first`, ...) so tolg muxes each leaf - IDENTICAL to
  // writing the fields conditionally by hand. `port_split_armed` records which
  // ports got arm-driven so the now-redundant post-if whole-store is dropped.
  absl::flat_hash_map<std::string, std::string> whole_port_split;  // src temp -> port prefix
  absl::flat_hash_set<std::string> port_split_armed;               // ports driven by arm distribution
  int arm_split_tmp = 0;

  // base/interior name -> its tuple-port dotted path (if it is one).
  auto resolve_port_path = [&](std::string_view name) -> std::optional<std::string> {
    if (port_prefix.contains(name)) {
      return std::string(name);
    }
    if (auto it = tget_alias.find(name); it != tget_alias.end()) {
      return it->second;
    }
    return std::nullopt;
  };

  // SSA-version a scalar LHS name (same rule as the has_dest LHS path below).
  // Fills pending_* for the deferred rename_map update (applied AFTER the RHS).
  auto version_lhs = [&](std::string_view lhs_view, std::string& pending_lhs, std::string& pending_ssa) -> std::string {
    std::string out_name;
    if (is_user_var(lhs_view) && !reg_names.contains(lhs_view)) {
      if (auto seen_it = seen_lhs.find(lhs_view); seen_it != seen_lhs.end()) {
        int n = ssa_count[*seen_it] + 1;
        out_name.assign(lhs_view);
        out_name.append("___ssa_");
        out_name.append(std::to_string(n));
        pending_lhs.assign(lhs_view);
        pending_ssa = out_name;
      } else {
        std::string lhs_str{lhs_view};
        seen_lhs.insert(lhs_str);
        rename_map.try_emplace(lhs_str, lhs_str);
        out_name = std::move(lhs_str);
      }
    } else {
      out_name.assign(lhs_view);
    }
    return out_name;
  };

  // Rewrite `tuple_get(dst, port, 'f'[, 'g'...])` (a tuple-port field READ)
  // into a scalar `store(dst, ref 'port.f.g')`. An interior (non-leaf) read
  // records an alias and emits nothing (a deeper tuple_get resolves through
  // it).
  auto try_rewrite_port_tuple_get = [&](const Lnast_nid& child) -> bool {
    std::vector<Lnast_nid> kids;
    for (auto c : lnast->children(child)) {
      kids.push_back(c);
    }
    if (kids.size() < 3 || !Lnast_ntype::is_ref(lnast->get_type(kids[0])) || !Lnast_ntype::is_ref(lnast->get_type(kids[1]))) {
      return false;
    }
    auto base = resolve_port_path(lnast->get_name(kids[1]));
    if (!base) {
      return false;
    }
    std::string path = *base;
    for (size_t i = 2; i < kids.size(); ++i) {
      if (!Lnast_ntype::is_const(lnast->get_type(kids[i]))) {
        return false;  // runtime index — not a static tuple-port field access
      }
      path.push_back('.');
      path.append(unquote_field(lnast->get_name(kids[i])));
    }
    auto dst = std::string(lnast->get_name(kids[0]));
    if (port_in_leaf.contains(path) || port_out_leaf.contains(path)) {
      auto st = staging->add_child(new_stmts, Lnast_ntype::create_store());
      if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
        staging->set_srcid(st, lnast->get_srcid(child));
      }
      staging->add_child(st, Lnast_node::create_ref(dst));
      staging->add_child(st, Lnast_node::create_ref(path));
      tget_alias.insert_or_assign(std::move(dst), std::move(path));
      return true;
    }
    if (port_prefix.contains(path)) {
      // Interior — defer to the deeper read. A WHOLE use of the sub-tuple
      // (`const l = p.u`, `f(din=p.u)`) reads it by its port path, which the
      // runner rebuilds from the ABI leaves (the temp itself has no driver).
      rename_map.insert_or_assign(dst, path);
      tget_alias.insert_or_assign(std::move(dst), std::move(path));
      return true;
    }
    return false;
  };

  // Split the named prefix of an indexed output write. Array indices
  // remain operands on the now-flat port, just as for an array at the root.
  auto indexed_port_store = [&](const std::vector<Lnast_nid>& kids, const Lnast_nid& parent, const Lnast_nid& src) {
    auto path = resolve_port_path(lnast->get_name(kids.front()));
    if (!path) {
      return false;
    }
    for (size_t i = 1; i + 2 < kids.size(); ++i) {
      if (!Lnast_ntype::is_const(lnast->get_type(kids[i]))) {
        break;
      }
      path->push_back('.');
      path->append(unquote_field(lnast->get_name(kids[i])));
      const auto* port = meta.find(*path);
      if (port_out_leaf.contains(*path) && port && port->array_size > 0) {
        const auto st = staging->add_child(parent, Lnast_ntype::create_store());
        staging->set_srcid(st, lnast->get_srcid(src));
        staging->add_child(st, Lnast_node::create_ref(*path));
        for (++i; i < kids.size(); ++i) {
          copy_with_rename(lnast, kids[i], staging, st, rename_map);
        }
        return true;
      }
    }
    return false;
  };

  // Rewrite a field `store(port, 'f'[, 'g'...], value)` (a tuple-port field
  // WRITE) into a scalar leaf `store(port.f.g, value)` (SSA-versioned LHS).
  auto try_rewrite_port_store = [&](const Lnast_nid& child) -> bool {
    std::vector<Lnast_nid> kids;
    for (auto c : lnast->children(child)) {
      kids.push_back(c);
    }
    if (kids.size() < 3 || !Lnast_ntype::is_ref(lnast->get_type(kids[0]))) {
      return false;  // 2-child scalar store (or odd shape) — normal path
    }
    if (indexed_port_store(kids, new_stmts, child)) {
      return true;
    }
    auto base = resolve_port_path(lnast->get_name(kids[0]));
    if (!base) {
      return false;
    }
    std::string path = *base;
    for (size_t i = 1; i + 1 < kids.size(); ++i) {
      if (!Lnast_ntype::is_const(lnast->get_type(kids[i]))) {
        return false;
      }
      path.push_back('.');
      path.append(unquote_field(lnast->get_name(kids[i])));
    }
    if (!port_out_leaf.contains(path)) {
      return false;  // not a known tuple-output leaf
    }
    std::string pending_lhs;
    std::string pending_ssa;
    auto out_name = version_lhs(path, pending_lhs, pending_ssa);
    auto st = staging->add_child(new_stmts, Lnast_ntype::create_store());
    if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
      staging->set_srcid(st, lnast->get_srcid(child));
    }
    staging->add_child(st, Lnast_node::create_ref(out_name));
    copy_with_rename(lnast, kids.back(), staging, st, rename_map);
    if (!pending_lhs.empty()) {
      ++ssa_count[pending_lhs];
      rename_map[pending_lhs] = pending_ssa;
    }
    return true;
  };

  // Split a WHOLE-tuple write to a tuple-typed OUTPUT port — a 2-child
  // `store(p, src)` whose dest `p` is an output prefix — into one scalar store
  // per flattened output leaf: `p.first = src.first`, `p.second = src.second`,
  // … The per-leaf value is pulled from `src` with a `tuple_get` (`src` is a
  // normal tuple temp/var, e.g. a `(first=1, second=2)` literal built by
  // `tuple_add`); if `src` is itself a tuple INPUT port the leaves are bound
  // leaf-to-leaf. Without this split tolg records a driver for `p`/`src` but
  // none for the flattened leaf names, so the output finalize loop reports
  // `p.first` undriven.
  int whole_store_tmp = 0;
  auto try_rewrite_port_whole_store = [&](const Lnast_nid& child) -> bool {
    std::vector<Lnast_nid> kids;
    for (auto c : lnast->children(child)) {
      kids.push_back(c);
    }
    if (kids.size() != 2 || !Lnast_ntype::is_ref(lnast->get_type(kids[0])) || !Lnast_ntype::is_ref(lnast->get_type(kids[1]))) {
      return false;  // not a plain 2-child `store(dst, src)`
    }
    std::string prefix(lnast->get_name(kids[0]));
    if (port_split_armed.contains(prefix)) {
      return true;  // a conditional whole-tuple write already drove the leaves
                    // per arm
    }
    if (!port_prefix.contains(prefix)) {
      return false;  // dest is not a tuple-port prefix — normal scalar store
    }
    const std::string dot_prefix = prefix + ".";
    // src may need a rename (a reassigned comb net); also resolve whether src
    // is itself a tuple input port (then the leaves are read directly, not via
    // get).
    std::string src_name(lnast->get_name(kids[1]));
    if (auto it = rename_map.find(src_name); it != rename_map.end()) {
      src_name = it->second;
    }
    auto src_port = resolve_port_path(lnast->get_name(kids[1]));
    bool any = false;
    for (const auto& f : flat_outputs) {
      if (f.name.size() <= dot_prefix.size() || f.name.compare(0, dot_prefix.size(), dot_prefix) != 0) {
        continue;  // not a leaf under this prefix
      }
      any = true;
      const std::string sub = f.name.substr(dot_prefix.size());  // "first" | "s.n"
      std::string value_ref;                                     // the per-leaf RHS ref name
      if (src_port) {
        value_ref = *src_port + "." + sub;  // leaf-to-leaf from a tuple input port
      } else {
        // One multi-field `tuple_get(tmp, src, 's', 'n', …)` per leaf —
        // constprop resolves a multi-segment path in a single node (a chained
        // `t1 = src['s'] ; t2 = t1['n']` left the intermediate sub-tuple temp
        // unresolved for a runtime field).
        std::string tmp = next_projection("%ws_", whole_store_tmp);
        auto tg = staging->add_child(new_stmts, Lnast_ntype::create_tuple_get());
        if (Lnast::srcid_carries(Lnast_ntype::create_tuple_get())) {
          staging->set_srcid(tg, lnast->get_srcid(child));
        }
        staging->add_child(tg, Lnast_node::create_ref(tmp));
        staging->add_child(tg, Lnast_node::create_ref(src_name));
        for (size_t pos = 0; pos != std::string::npos;) {
          size_t dot = sub.find('.', pos);
          std::string field = (dot == std::string::npos) ? sub.substr(pos) : sub.substr(pos, dot - pos);
          staging->add_child(tg, Lnast_node::create_const(field));
          pos = (dot == std::string::npos) ? std::string::npos : dot + 1;
        }
        value_ref = std::move(tmp);
      }
      std::string pending_lhs;
      std::string pending_ssa;
      auto out_name = version_lhs(f.name, pending_lhs, pending_ssa);
      auto st = staging->add_child(new_stmts, Lnast_ntype::create_store());
      if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
        staging->set_srcid(st, lnast->get_srcid(child));
      }
      staging->add_child(st, Lnast_node::create_ref(out_name));
      staging->add_child(st, Lnast_node::create_ref(value_ref));
      if (!pending_lhs.empty()) {
        ++ssa_count[pending_lhs];
        rename_map[pending_lhs] = pending_ssa;
      }
    }
    return any;
  };

  // Port-aware deep copy for a control-flow subtree (the arms of an `if`):
  // identical to copy_with_rename, but ALSO rewrites tuple-port field READS
  // nested inside the branch (`tuple_get(dst, ar, 'x')` → `store(dst, ref
  // 'ar.x')`) so a port read used inside an if-EXPRESSION (`res = if c { ar.x }
  // …`) lowers to the flattened leaf, exactly like the same read at the top
  // level. Interior reads (`ar.x.a` chains) record an alias and emit nothing,
  // resolved by the deeper read — matching the top-level
  // try_rewrite_port_tuple_get.
  std::function<void(const Lnast_nid&, const Lnast_nid&)> copy_branch_port_aware = [&](const Lnast_nid& src_nid, const Lnast_nid& dst_parent) {
    auto type = lnast->get_type(src_nid);
    if (Lnast_ntype::is_tuple_get(type)) {
      std::vector<Lnast_nid> kids;
      for (auto c : lnast->children(src_nid)) {
        kids.push_back(c);
      }
      if (kids.size() >= 3 && Lnast_ntype::is_ref(lnast->get_type(kids[0])) && Lnast_ntype::is_ref(lnast->get_type(kids[1]))) {
        if (auto base = resolve_port_path(lnast->get_name(kids[1]))) {
          std::string path = *base;
          bool ok = true;
          for (size_t i = 2; i < kids.size(); ++i) {
            if (!Lnast_ntype::is_const(lnast->get_type(kids[i]))) {
              ok = false;  // runtime index — not a static field access
              break;
            }
            path.push_back('.');
            path.append(lnast->get_name(kids[i]));
          }
          if (ok) {
            auto dst = std::string(lnast->get_name(kids[0]));
            if (port_in_leaf.contains(path) || port_out_leaf.contains(path)) {
              auto st = staging->add_child(dst_parent, Lnast_ntype::create_store());
              if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
                staging->set_srcid(st, lnast->get_srcid(src_nid));
              }
              staging->add_child(st, Lnast_node::create_ref(dst));
              staging->add_child(st, Lnast_node::create_ref(path));
              tget_alias.insert_or_assign(std::move(dst), std::move(path));
              return;
            }
            if (port_prefix.contains(path)) {
              rename_map.insert_or_assign(dst, path);  // a whole use reads the port path (see the straight-line twin)
              tget_alias.insert_or_assign(std::move(dst),
                                          std::move(path));  // interior
              return;
            }
          }
        }
      }
      // fall through: a non-port tuple_get is copied generically
    }
    if (Lnast_ntype::is_store(type)) {
      // A WHOLE-tuple write inside an arm whose destination is a tuple-output
      // port: either a copy to a temp that feeds a post-if whole-store
      // (`___p0 = ___pN`, with a later `store(p,___p0)`), or a direct
      // `store(p, %tuple)` (`if s { r = (a=…, b=…) }`). Distribute it into one
      // per-leaf write `store(p.first, ___pN.first)`, ... so each output leaf
      // is driven in the arm and tolg muxes it against the other arm (or the
      // value before the `if`). This is exactly the hand-written conditional
      // per-field form. For the temp form the post-if whole-store is then
      // dropped (port_split_armed, below); the direct form has none.
      {
        std::vector<Lnast_nid> kids;
        for (auto c : lnast->children(src_nid)) {
          kids.push_back(c);
        }
        if (kids.size() == 2 && Lnast_ntype::is_ref(lnast->get_type(kids[0])) && Lnast_ntype::is_ref(lnast->get_type(kids[1]))) {
          const std::string dst_name(lnast->get_name(kids[0]));
          const auto pit = whole_port_split.find(dst_name);
          const bool via_temp = pit != whole_port_split.end();
          if (via_temp || port_prefix.contains(dst_name)) {
            const std::string& port = via_temp ? pit->second : dst_name;
            const std::string dot_port = port + ".";
            std::string src_name(lnast->get_name(kids[1]));
            if (auto rit = rename_map.find(src_name); rit != rename_map.end()) {
              src_name = rit->second;
            }
            auto src_port = resolve_port_path(lnast->get_name(kids[1]));
            bool any = false;
            for (const auto& f : flat_outputs) {
              if (f.name.size() <= dot_port.size() || f.name.compare(0, dot_port.size(), dot_port) != 0) {
                continue;  // not a leaf under this port
              }
              any = true;
              const std::string sub = f.name.substr(dot_port.size());  // "first" | "lo.hi"
              std::string value_ref;                                   // the per-leaf RHS ref name
              if (src_port) {
                value_ref = *src_port + "." + sub;  // leaf-to-leaf from a tuple input port
              } else {
                std::string tmp = next_projection("%aws_", arm_split_tmp);
                auto tg = staging->add_child(dst_parent, Lnast_ntype::create_tuple_get());
                if (Lnast::srcid_carries(Lnast_ntype::create_tuple_get())) {
                  staging->set_srcid(tg, lnast->get_srcid(src_nid));
                }
                staging->add_child(tg, Lnast_node::create_ref(tmp));
                staging->add_child(tg, Lnast_node::create_ref(src_name));
                for (size_t pos = 0; pos != std::string::npos;) {
                  size_t dot = sub.find('.', pos);
                  std::string field = (dot == std::string::npos) ? sub.substr(pos) : sub.substr(pos, dot - pos);
                  staging->add_child(tg, Lnast_node::create_const(field));
                  pos = (dot == std::string::npos) ? std::string::npos : dot + 1;
                }
                value_ref = std::move(tmp);
              }
              auto st = staging->add_child(dst_parent, Lnast_ntype::create_store());
              if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
                staging->set_srcid(st, lnast->get_srcid(src_nid));
              }
              staging->add_child(st, Lnast_node::create_ref(f.name));  // BASE leaf name (branch write)
              staging->add_child(st, Lnast_node::create_ref(value_ref));
            }
            if (any) {
              if (via_temp) {
                port_split_armed.insert(port);
              }
              return;
            }
          }
        }
      }
      // A field WRITE to a tuple-output leaf nested in an if-arm
      // (`store(p,'first',v)`) → a 2-child `store(p.first, v)` on the BASE
      // leaf name. tolg's lower_branch merges the same base-name writes
      // from both arms into the output Mux, so (unlike a top-level field
      // write) this is NOT SSA-versioned — it stays on `p.first` exactly
      // like any other in-branch comb write.
      std::vector<Lnast_nid> kids;
      for (auto c : lnast->children(src_nid)) {
        kids.push_back(c);
      }
      if (kids.size() >= 3 && Lnast_ntype::is_ref(lnast->get_type(kids[0]))) {
        if (indexed_port_store(kids, dst_parent, src_nid)) {
          return;
        }
        if (auto base = resolve_port_path(lnast->get_name(kids[0]))) {
          std::string path = *base;
          bool ok = true;
          for (size_t i = 1; i + 1 < kids.size(); ++i) {
            if (!Lnast_ntype::is_const(lnast->get_type(kids[i]))) {
              ok = false;
              break;
            }
            path.push_back('.');
            path.append(lnast->get_name(kids[i]));
          }
          if (ok && port_out_leaf.contains(path)) {
            auto st = staging->add_child(dst_parent, Lnast_ntype::create_store());
            if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
              staging->set_srcid(st, lnast->get_srcid(src_nid));
            }
            staging->add_child(st, Lnast_node::create_ref(path));
            copy_branch_port_aware(kids.back(),
                                   st);  // value: rename + nested port reads
            return;
          }
        }
      }
      // fall through: a non-port store is copied generically
    }
    Lnast_nid new_nid;
    if (Lnast_ntype::is_ref(type)) {
      std::string_view name = lnast->get_name(src_nid);
      auto it = rename_map.find(name);
      new_nid = staging->add_child(dst_parent, Lnast_node::create_ref(it != rename_map.end() ? std::string_view{it->second} : name));
    } else if (Lnast_ntype::is_const(type)) {
      new_nid = staging->add_child(dst_parent, Lnast_node::create_const(lnast->get_name(src_nid)));
    } else if (Lnast_ntype::is_invalid(type)) {
      new_nid = staging->add_child(dst_parent, Lnast_node::create_invalid());
    } else {
      new_nid = staging->add_child(dst_parent, type);
    }
    if (Lnast::srcid_carries(type)) {
      staging->set_srcid(new_nid, lnast->get_srcid(src_nid));
    }
    for (auto c : lnast->children(src_nid)) {
      // A named argument or tuple field label is structural. Only the
      // value is a read, even when the label also names a record port.
      if ((Lnast_ntype::is_tuple_add(type) || Lnast_ntype::is_func_call(type)) && Lnast_ntype::is_store(lnast->get_type(c))) {
        auto st = staging->add_child(new_nid, Lnast_ntype::create_store());
        if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
          staging->set_srcid(st, lnast->get_srcid(c));
        }
        bool first_field_child = true;
        for (auto c2 : lnast->children(c)) {
          if (first_field_child) {
            copy_subtree(lnast, c2, staging, st);  // field key — verbatim
            first_field_child = false;
          } else {
            copy_branch_port_aware(c2, st);
          }
        }
        continue;
      }
      copy_branch_port_aware(c, new_nid);
    }
  };

  // Per-statement processing of the straight-line body.  Defined as a recursive
  // helper so a bare `{ }` lexical block (an unconditional nested `stmts`) can
  // be INLINED into the current scope — its reads then follow the live
  // rename_map and its writes version + carry out, instead of being copied
  // verbatim (which disconnected the block's outer-variable writes from the SSA
  // chain and dropped them after the block).
  std::function<void(const Lnast_nid&)> process_child = [&](const Lnast_nid& child) {
    auto type = lnast->get_type(child);

    // Tuple-typed PORT field accesses are flattened to their dotted leaf names
    // (see the helpers above) so they lower like the hand-flattened twin.
    if (has_tuple_ports) {
      if (Lnast_ntype::is_tuple_get(type) && try_rewrite_port_tuple_get(child)) {
        return;
      }
      if (Lnast_ntype::is_store(type) && try_rewrite_port_store(child)) {
        return;
      }
      if (Lnast_ntype::is_store(type) && try_rewrite_port_whole_store(child)) {
        return;
      }
    }

    // A `store` with ≥3 children is the tuple_set form (an in-place
    // field write `t.f = v`), which must NOT be SSA-versioned: both `t.x = …`
    // and `t.y = …` mutate the same bundle version. Only a 2-child store (the
    // scalar/wire write) versions like `assign`. (tuple_set itself is excluded
    // by stmt_has_dest's enum range; store falls inside it, hence this guard.)
    bool has_dest = stmt_has_dest(type);
    if (has_dest && Lnast_ntype::is_store(type)) {
      size_t nchild = 0;
      for (auto sub : lnast->children(child)) {
        (void)sub;
        if (++nchild > 2) {
          break;
        }
      }
      has_dest = (nchild <= 2);
    }
    // A `declare(var, type, mode)` introduces a name + type but is
    // NOT a value write (the value is a separate `store`). It must not be
    // SSA-versioned, and must not mark the var as "seen" — otherwise the
    // first value store becomes a spurious reassignment (var → var___ssa_1),
    // diverging the declaration from its value. (declare falls inside
    // stmt_has_dest's enum range, hence this guard.) Copy it verbatim.
    if (has_dest && Lnast_ntype::is_declare(type)) {
      has_dest = false;
    }

    // ── Statements with a write dest as first child: apply SSA renaming ────
    if (has_dest) {
      auto stmt_node = staging->add_child(new_stmts, type);
      // Carry the statement's SourceId across the SSA rebuild.
      if (Lnast::srcid_carries(type)) {
        staging->set_srcid(stmt_node, lnast->get_srcid(child));
      }

      // Defer rename_map update until after RHS is fully copied so that a
      // self-referencing assignment like `t = t + 1` (second assignment)
      // reads the *previous* SSA version of `t` on the RHS, not the new one.
      std::string pending_lhs;  // empty = no deferred update
      std::string pending_ssa;

      bool first = true;
      for (auto sub : lnast->children(child)) {
        if (first) {
          // ── LHS ────────────────────────────────────────────────────────
          // Read via string_view; only materialize std::string when we have
          // to insert into the rename/ssa maps.
          std::string_view lhs_view = lnast->get_name(sub);
          std::string out_name;

          if (is_user_var(lhs_view) && !reg_names.contains(lhs_view)) {
            if (auto seen_it = seen_lhs.find(lhs_view); seen_it != seen_lhs.end()) {
              // Preview next SSA version — do NOT touch rename_map yet.
              int n = ssa_count[*seen_it] + 1;
              out_name.reserve(lhs_view.size() + 6 + 6);
              out_name.assign(lhs_view);
              out_name.append("___ssa_");
              out_name.append(std::to_string(n));
              pending_lhs.assign(lhs_view);
              pending_ssa = out_name;
            } else {
              std::string lhs_str{lhs_view};
              seen_lhs.insert(lhs_str);
              // Initialise identity mapping so RHS reads work correctly
              // even before a rename is needed.
              rename_map.try_emplace(lhs_str, lhs_str);
              out_name = std::move(lhs_str);
            }
          } else {
            out_name.assign(lhs_view);
          }
          staging->add_child(stmt_node, Lnast_node::create_ref(out_name));
          first = false;
        } else {
          // ── RHS: rename_map still holds OLD mapping — correct. ──────────
          copy_with_rename(lnast, sub, staging, stmt_node, rename_map);
        }
      }

      // Apply deferred update: subsequent statements now see the new SSA name.
      if (!pending_lhs.empty()) {
        ++ssa_count[pending_lhs];
        rename_map[pending_lhs] = pending_ssa;
      }
    } else if (Lnast_ntype::is_func_call(type)) {
      // fcall(dst, callee, args...): dst and callee copy verbatim, but the
      // ARGUMENT reads must follow the rename map — an instance fed by a
      // reassigned wire reads its latest version, not the first one. A named
      // arg `store(param, value)` renames only the value (never the formal
      // parameter name).
      auto stmt_node = staging->add_child(new_stmts, type);
      if (Lnast::srcid_carries(type)) {
        staging->set_srcid(stmt_node, lnast->get_srcid(child));
      }
      int pos = 0;
      for (auto sub : lnast->children(child)) {
        if (pos < 2) {
          copy_subtree(lnast, sub, staging, stmt_node);  // dst tmp + callee name
        } else if (Lnast_ntype::is_store(lnast->get_type(sub))) {
          auto arg_node = staging->add_child(stmt_node, Lnast_ntype::create_store());
          if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
            staging->set_srcid(arg_node, lnast->get_srcid(sub));
          }
          bool first_arg_child = true;
          for (auto a2 : lnast->children(sub)) {
            if (first_arg_child) {
              copy_subtree(lnast, a2, staging, arg_node);  // formal param name
              first_arg_child = false;
            } else {
              copy_with_rename(lnast, a2, staging, arg_node, rename_map);
            }
          }
        } else {
          copy_with_rename(lnast, sub, staging, stmt_node,
                           rename_map);  // positional arg
        }
        ++pos;
      }
    } else if (Lnast_ntype::is_tuple_get(type) || Lnast_ntype::is_tuple_add(type) || Lnast_ntype::is_tuple_concat(type) || Lnast_ntype::is_attr_get(type)
               || Lnast_ntype::is_attr_set(type) || Lnast_ntype::is_store(type)) {
      // A `store` reaching here is the >=3-child TUPLE_SET form (`arr[i] = v`,
      // `t.f = v`) — has_dest was cleared above so the bundle write is not
      // versioned. Its target binds the LIVE version (rename_target below) and
      // its INDEX and VALUE operands are plain READS that must follow the live
      // rename_map exactly like every other read. They used to fall through to
      // the structural `else` and be copied VERBATIM, so `mut m = 7;
      // m = <expr>; arr[0] = m` stored the DECLARATION value: the def was
      // renamed to `m___ssa_1` while this use stayed on the stale base `m`,
      // which constprop then folded to 7 and DCE deleted the real write. A
      // scalar `o = m` in the same def was correct, which is why it read as an
      // array-store bug. See lhdsuite fixme.md 1h.
      //
      // dst/tuple_get/tuple_add/tuple_concat/attr_get/attr_set: the first
      // child is the target (a temp/user var being read, or — for attr_set —
      // the entity being attributed) copied VERBATIM (these aren't
      // SSA-versioned, as before), but the remaining children are READS that
      // must follow the live
      // rename_map — e.g. a `tuple_get` memory-read index, or a `tuple_add`
      // field, that reads an SSA-versioned comb net (a wire reassigned after
      // its declaration-time poison) must resolve to the live driver, not the
      // stale base. (mem_multidim_rw: `data[raddr]` read the poison `raddr`
      // base instead of `raddr___ssa_1 = {ri,rj}`.) For `attr_set` the value
      // operand is likewise a read: a `clock_pin`/`reset_pin` driven by an
      // INTERNAL wire (a gated/derived/buffered clock — `attr_set q clock_pin
      // gclk`) must resolve to the wire's live SSA driver (`gclk___ssa_1 =
      // clk`), not the declaration-time `gclk = 0ub?` poison — otherwise the
      // flop clock binds to an invalid/unknown const.
      auto stmt_node = staging->add_child(new_stmts, type);
      if (Lnast::srcid_carries(type)) {
        staging->set_srcid(stmt_node, lnast->get_srcid(child));
      }
      // A tuple_set-store / tuple_add TARGET is a READ-MODIFY of the bundle:
      // it must bind the LIVE version, not the base. A prior WHOLE
      // reassignment (`arr = f(x)` — a 2-child store) IS versioned by the
      // has_dest arm, so a verbatim target here landed `arr[0] = d` on the
      // dead base while every later read resolved to arr___ssa_1 — the
      // element write silently vanished. For a never-reassigned bundle (or a
      // reg/memory — never in rename_map) the rename is a no-op and the base
      // name is kept exactly as before. tuple_get/tuple_concat dsts (fresh
      // temps) and attr_get/attr_set entities stay verbatim.
      // `x.[valid] = c` (attr_set(x, 'valid', c)) changes the valid of the
      // value x holds NOW: after `x = d` it is x___ssa_1's, not the stale
      // declaration version's (the write vanished, and
      // `x.[valid]` read the assignment's valid).
      const auto key_sub = lnast->get_sibling_next(lnast->get_first_child(child));
      const bool valid_set
          = Lnast_ntype::is_attr_set(type) && !key_sub.is_invalid() && Lnast_ntype::is_const(lnast->get_type(key_sub)) && lnast->get_name(key_sub) == "valid";
      const bool rename_target = Lnast_ntype::is_store(type) || Lnast_ntype::is_tuple_add(type) || valid_set;
      bool first = true;
      for (auto sub : lnast->children(child)) {
        if (first) {
          if (rename_target) {
            copy_with_rename(lnast, sub, staging, stmt_node, rename_map);
          } else {
            copy_subtree(lnast, sub, staging, stmt_node);  // target — verbatim
          }
          first = false;
        } else if (Lnast_ntype::is_tuple_add(type) && Lnast_ntype::is_store(lnast->get_type(sub))) {
          // Named tuple-literal field `store(ref key, val)`: the key is a
          // structural FIELD LABEL (never a variable read) — renaming it when
          // a same-named var is live (`data` field next to a `data` local)
          // corrupts the bundle field name. Key verbatim; value renamed.
          // (Mirrors the func_call named-arg formal handling above.)
          auto arg_node = staging->add_child(stmt_node, Lnast_ntype::create_store());
          if (Lnast::srcid_carries(Lnast_ntype::create_store())) {
            staging->set_srcid(arg_node, lnast->get_srcid(sub));
          }
          bool first_field_child = true;
          for (auto a2 : lnast->children(sub)) {
            if (first_field_child) {
              copy_subtree(lnast, a2, staging, arg_node);  // field key
              first_field_child = false;
            } else {
              copy_with_rename(lnast, a2, staging, arg_node, rename_map);
            }
          }
        } else {
          copy_with_rename(lnast, sub, staging, stmt_node, rename_map);  // reads
        }
      }
    } else {
      // Control-flow / structural nodes (if, func_def, always_ff body, …).
      // The lowerer's lower_branch() + Mux logic merges base-name WRITES, so a
      // branch body must keep its write targets on the BASE name. But its READS
      // must follow the live rename_map: another scope (always_ff, nested if)
      // that reads a comb net the straight-line scope already SSA-versioned
      // must see the versioned driver, not the net's declaration-time poison —
      // copying verbatim left those reads on the stale base (the bug that
      // dropped the FIFO `outDataReg <= IN_data` override: its guards
      // `empty`/`outputReady`/`doInsert` read the `0ub?` poison and folded to
      // constants). So copy WITH rename. Regs are never in rename_map (flop q
      // semantics) so reg writes stay base; for comb vars (re)written in this
      // branch we first do the carry-in below — bind the base name to its
      // current version and reset the rename to base — so those writes stay on
      // the base for the Mux merge while everything else reads the live
      // version.
      if (Lnast_ntype::is_if_like(type)) {
        absl::flat_hash_set<std::string> bwrites;
        collect_branch_writes(child, bwrites);
        for (const auto& var : bwrites) {
          auto it = rename_map.find(var);
          if (it != rename_map.end() && it->second != var) {
            auto st = staging->add_child(new_stmts, Lnast_ntype::create_store());
            staging->add_child(st, Lnast_node::create_ref(var));
            staging->add_child(st, Lnast_node::create_ref(it->second));
            it->second = var;  // branch writes + post-branch reads use the merged base
          }
        }
        // Reads inside the branch follow the live rename_map (so a versioned
        // comb net read here resolves to its driver, not its poison base);
        // writes were reset to base above so the Mux merge still works; regs
        // aren't versioned. With tuple-typed ports, also rewrite tuple-port
        // field READS nested in the arms (a port read used inside an
        // if-EXPRESSION) to their flattened leaf — copy_with_rename alone would
        // leave the `tuple_get(ar,'x')` with no driver.
        if (has_tuple_ports) {
          copy_branch_port_aware(child, new_stmts);
        } else {
          copy_with_rename(lnast, child, staging, new_stmts, rename_map);
        }
      } else if (Lnast_ntype::is_stmts(type)) {
        // A bare `{ }` lexical block runs unconditionally: inline its
        // statements into the straight-line scope (same rename_map) so reads
        // see the live version and writes thread out.  (Copying verbatim left
        // the block's outer writes on the stale base name, disconnected from
        // the SSA chain — e.g. a `set_mask` bit-init/accumulate emitted inside
        // an unrolled-loop block was dropped, scrambling the result.)
        for (auto gc : lnast->children(child)) {
          process_child(gc);
        }
      } else if (stmt_is_scope_barrier(type)) {
        // A LOOP is a scope barrier for RENAMING — the runner unrolls it and a
        // later elaboration round SSAs the result inline — but its body still
        // WRITES outer names, and copying it verbatim left rename_map
        // untouched. That is a miscompile on BOTH sides: the body reads and
        // writes the BASE name (so it saw the DECLARATION's value, not the
        // live one), and every post-loop read stayed bound to the pre-loop
        // version (so it never saw what the loop computed). Measured on
        //     mut a:u8 = 0;  a = 7;  for j in 0..=1 { a = (a + 1)#[0..=7] };  o = a
        // which answered `o = 7`: the loop ran against the declare's 0 and its
        // result was discarded. (A name written only ONCE before the loop is
        // not in rename_map, which is why the same design with `mut a:u8 = 7`
        // was correct and hid this for so long.)
        //
        // Do exactly what an if-branch does above: carry in by materializing
        // `base = <live version>` ahead of the loop and resetting the rename to
        // base, so the body reads the live value and post-loop reads see the
        // body's writes.
        if (Lnast_ntype::is_for(type) || Lnast_ntype::is_while(type)) {
          absl::flat_hash_set<std::string> lwrites;
          collect_branch_writes(child, lwrites);
          // SORTED: the carry-in stores land in the emitted LNAST, and a hash
          // set's iteration order is not a stable function of the source. The
          // compile cache compares generations byte for byte, so an unordered
          // emission would make a warm run differ from a cold one for no
          // semantic reason.
          std::vector<std::string> ordered(lwrites.begin(), lwrites.end());
          std::sort(ordered.begin(), ordered.end());
          for (const auto& var : ordered) {
            auto it = rename_map.find(var);
            if (it != rename_map.end() && it->second != var) {
              auto st = staging->add_child(new_stmts, Lnast_ntype::create_store());
              staging->add_child(st, Lnast_node::create_ref(var));
              staging->add_child(st, Lnast_node::create_ref(it->second));
              it->second = var;  // loop writes + post-loop reads use the base
            }
          }
        }
        if (Lnast_ntype::is_for(type) || Lnast_ntype::is_while(type)) {
          // Loop invariants still read the enclosing scope's live version.
          // Only names written by the loop were reset to their base above.
          // Copying all reads verbatim loses e.g. a runtime function argument
          // bound before a deferred loop, leaving its declaration-time poison.
          if (has_tuple_ports) {
            copy_branch_port_aware(child, new_stmts);
          } else {
            copy_with_rename(lnast, child, staging, new_stmts, rename_map);
          }
        } else {
          // Independent function scopes must not inherit outer SSA bindings.
          copy_subtree(lnast, child, staging, new_stmts);
        }
      } else {
        // DEFAULT: every remaining statement kind (cassert, timecheck, tick,
        // step, …) has only READ operands in THIS scope — and so does any
        // statement type added in the future. Copy with rename so those reads
        // bind the live SSA version; falling back to a verbatim copy here is
        // what silently bound reads to the declaration-time value (a cassert
        // guard folding against the stale base instead of the live driver).
        copy_with_rename(lnast, child, staging, new_stmts, rename_map);
      }
    }
  };
  // Pre-scan: map a post-if whole-store's source temp to its tuple-OUTPUT-port
  // prefix (`store(p, ___p0)` -> ___p0 maps to "p"), so a conditional
  // whole-tuple write building ___p0 in if-arms can be distributed per output
  // leaf (see copy_branch_port_aware / port_split_armed). Only ports with
  // output leaves.
  if (has_tuple_ports) {
    for (auto child : lnast->children(stmts_nid)) {
      if (!Lnast_ntype::is_store(lnast->get_type(child))) {
        continue;
      }
      std::vector<Lnast_nid> kids;
      for (auto c : lnast->children(child)) {
        kids.push_back(c);
      }
      if (kids.size() != 2 || !Lnast_ntype::is_ref(lnast->get_type(kids[0])) || !Lnast_ntype::is_ref(lnast->get_type(kids[1]))) {
        continue;
      }
      std::string_view dst_nm = lnast->get_name(kids[0]);
      if (!port_prefix.contains(dst_nm)) {
        continue;
      }
      const std::string dot_port = std::string(dst_nm) + ".";
      bool has_leaf = false;
      for (const auto& f : flat_outputs) {
        if (f.name.size() > dot_port.size() && f.name.compare(0, dot_port.size(), dot_port) == 0) {
          has_leaf = true;
          break;
        }
      }
      // Only expression-result temporaries may distribute their branch
      // writes into the consuming output. A register read (`out = state`)
      // observes q; redirecting a later state write here exposes din instead.
      const auto source = lnast->get_name(kids[1]);
      if (has_leaf && Lnast::is_tmp(source) && !reg_names.contains(source)) {
        whole_port_split[std::string(source)] = std::string(dst_nm);
      }
    }
  }

  for (auto child : lnast->children(stmts_nid)) {
    const auto dst = lnast->get_first_child(child);
    const auto group = default_fields.empty() || dst.is_invalid() || !Lnast_ntype::is_store(lnast->get_type(child)) ? default_fields.end()
                                                                                                                    : default_fields.find(lnast->get_name(dst));
    if (group == default_fields.end()) {
      process_child(child);
      continue;
    }
    const auto value = lnast->get_sibling_next(dst);
    I(value.is_valid() && lnast->is_last_child(value));
    const auto root_name = group->first;
    for (const auto& path : group->second) {
      const auto tmp = next_projection("%ws_", whole_store_tmp);
      auto get = staging->add_child(new_stmts, Lnast_ntype::create_tuple_get());
      staging->add_child(get, Lnast_node::create_ref(tmp));
      copy_with_rename(lnast, value, staging, get, rename_map);
      for (const auto field : absl::StrSplit(path, '.')) {
        staging->add_child(get, Lnast_node::create_const(field));
      }
      auto store = staging->add_child(new_stmts, Lnast_ntype::create_store());
      staging->add_child(store, Lnast_node::create_ref(absl::StrCat(root_name, ".", path)));
      staging->add_child(store, Lnast_node::create_ref(tmp));
    }
  }

  // Final-version write-back for io outputs: a top-level reassignment was
  // SSA-versioned (out -> out___ssa_N) but tolg exports the pin bound to the
  // BASE output name, so without a trailing rebind every write after the
  // first is dead and the first write wins. (Reg-mode outputs are exempt
  // from versioning above and need no rebind.)
  for (const auto& f : flat_outputs) {
    auto it = rename_map.find(f.name);
    if (it != rename_map.end() && it->second != f.name) {
      auto st = staging->add_child(new_stmts, Lnast_ntype::create_store());
      staging->add_child(st, Lnast_node::create_ref(f.name));
      staging->add_child(st, Lnast_node::create_ref(it->second));
    }
  }

  // Commit: replace the original LNAST body with the staging tree (and its
  // name pool — names are pool-relative int ids).
  lnast->replace_body(staging);
}
