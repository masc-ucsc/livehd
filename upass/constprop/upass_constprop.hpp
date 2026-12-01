//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "call_resolver.hpp"
#include "decl_facts.hpp"
#include "diag.hpp"
#include "hlop/dlop.hpp"
#include "lnast_ntype.hpp"
#include "range_bits.hpp"
#include "symbol_table.hpp"
#include "upass_core.hpp"

struct uPass_constprop : public upass::uPass {
public:
  uPass_constprop(std::shared_ptr<upass::Lnast_manager>&);
  uPass_constprop() = delete;
  virtual ~uPass_constprop() {}

  // Per-run setup: drop the bit-select source-kind cache (tmp names are unique
  // within a lambda walk, but a fresh run must start clean).
  void begin_iteration() override {
    non_int_bitsel_.clear();
    pending_illegal_.clear();
    poison_of_.clear();
  }

  // Store routes both arities; the cursor-walking assign/tuple_set
  // bodies stay as private helpers (subtree payloads don't ride the span).
  upass::Vote process_store(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  void        process_assign() override;
  upass::Vote process_plus(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_minus(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_mult(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_div(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_mod(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_shl(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_sra(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_bit_and(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_bit_or(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_bit_not(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_bit_xor(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_log_and(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_log_or(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_log_not(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_ne(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_eq(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_lt(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_le(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_gt(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_ge(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  void        process_if() override;

  // Bitwidth Insensitive Reduce
  upass::Vote process_red_or(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_red_and(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_red_xor(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_popcount(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;

  // Bit Manipulation
  upass::Vote process_sext(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_get_mask(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_set_mask(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  // `concat(dst, v_msb, w_msb, …, v_lsb, w_lsb)` — INTERLEAVED (value, width)
  // operand pairs, so the lanes are src[0], src[2], … and their window widths
  // src[1], src[3], …. Never walk the span as a flat lane list.
  upass::Vote process_concat(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;

  void        process_stmts_post() override;
  // At file-scope completion, fold every `pub` value export into
  // the Lnast's pub-values side channel (errors when not comptime-foldable).
  void        harvest_pub_values();
  void        process_declare() override;
  void        process_tuple_set() override;
  void        process_tuple_get() override;
  upass::Vote process_tuple_add(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_tuple_concat(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  void        process_attr_set() override;
  void        process_func_call() override;
  upass::Vote process_func_does(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_func_equals(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_func_has(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  upass::Vote process_func_case(std::string_view dst_name, Bundle& dst, upass::Src_span src) override;
  void        process_range() override;
  void        end_run() override;

  // Bundle-access check (optable.md): a comptime-known tuple access whose key
  // is out of bounds (positional) or names a non-existent field is a compile
  // error. Only fires when `base`'s bundle shape is resolved (non-empty,
  // non-scalar) — a runtime index or an unresolved/partial base is skipped.
  void check_tuple_access(const std::string& base, const std::string& seg, bool is_index);
  // Record `dst` as one entry read of the 1-D array `src` (any index), so
  // decl_facts::lookup_operand gives it the element's declared type.
  void note_array_entry_read(const std::string& dst, const std::string& src);

  // Inner-dimension bounds for all-index dotted paths (`b[2][10]` on
  // b:[4][8]u8); named segments stay legal nil-probes, scalar-leaf zero
  // chains (`(1,2)[0][0]`) stay legal sugar.
  void check_nested_tuple_access(const std::string& base, const std::string& key);

  // The emit decision rides the push VOTE: every value-op/store hook
  // returns classify_vote() (cursor-based evaluation, now constprop-private —
  // the base classify_statement virtual stays for the verifier/func_extract
  // REGION verdicts only).
  // Distinct name: a same-signature redeclaration would implicitly override
  // the base virtual (overrides_classify_statement() stays false, so the
  // runner must never see this through the base interface).
  upass::Emit_decision classify_statement_impl();
  upass::Vote          classify_vote() {
    return classify_statement_impl().kind == upass::Emit_kind::drop_subtree ? upass::Vote::drop : upass::Vote::keep;
  }

  // 2f-nil_diag: an arithmetic op that folded to a nil (Type::Nil) result —
  // an illegal/unsupported/degenerate op on comptime operands (a nil operand,
  // a degenerate width, …) — is a compile error; the garbage nil is never
  // stored. Returns true (and emits the diagnostic) when `r` is nil; the
  // fold templates then skip the store. Template bodies (in_template_body)
  // legally fold nil placeholders for unbound params, so they are exempt —
  // the genuine error resurfaces when the body is realized at a real call.
  bool report_arith_nil(const Dlop& r);

  // 2f-nil: a nil operand reaching a non-`==`/`!=` operator is an illegal use
  // of nil — nil is only valid in an equality test (`==`/`!=`) or a direct
  // assignment. Scans the operands; on the first nil it emits the diagnostic
  // and returns true so the fold template bails (no fold/store). Template
  // bodies fold nil placeholders for unbound params, so they are exempt.
  bool report_nil_operand(upass::Src_span src);

  // A bit reduction (`foo#|/&/^/+`) requires foo to be an integer/boolean. The
  // reduction node only sees the get_mask result tmp, so process_get_mask
  // records here the names of get_mask results whose SOURCE was a string / enum
  // / tuple / array; push_reduction looks the tmp up and errors. Cleared per run
  // in begin_iteration (tmp names are unique within a lambda walk).
  absl::flat_hash_set<std::string> non_int_bitsel_;
  bool                             report_reduction_nonint(upass::Src_span src);
  // True when `o` may be reduced as an integer/boolean scalar (or is a range /
  // unresolved runtime value). Typed arrays return false even though their
  // ordinary get/set-mask bit view is legal: array reductions are not.
  bool                             is_bitselectable_operand(const upass::Operand& o);

  // Typed positional arrays have a language-level packed bit view. Element 0
  // occupies the least-significant lane; each lane uses the declared element
  // width rather than the value's significant width. Named bundles remain
  // unordered and deliberately do not pass through this conversion.
  std::optional<Dlop> positional_array_bitview(const upass::Operand& o);

  // Write a packed scalar back into an already-shaped typed positional array,
  // one declared-width lane at a time. Returns false when `name` is not such an
  // array or its concrete positional shape is unavailable.
  bool scatter_positional_array(std::string_view name, const Dlop& packed);

  // Provenance of a plain copy `lhs = rhs` (Symbol_table::tget_origin).
  void note_copy_origin(std::string_view lhs, std::string_view rhs, bool rhs_table_backed);
  void drop_copy_origin(std::string_view lhs);
  // `name`, or its SSA base, when it carries a declared type of its own.
  [[nodiscard]] std::string own_declared_type_name(std::string_view name) const;

  static void set_function_registry(const std::vector<std::shared_ptr<Lnast>>& lnasts);
  static void clear_function_registry() noexcept { function_registry.clear(); }

  // Unresolved live imports recorded during the walk: (unit that
  // hit the import, import string as written). pass.upass either surfaces
  // them as errors or hands them to the kernel's iterate loop (import_defer).
  struct Pending_import {
    std::string unit;
    std::string text;
  };
  static void                               reset_pending_imports() { pending_imports_.clear(); }
  static const std::vector<Pending_import>& pending_imports() { return pending_imports_; }

  // Unit/tree names that appear in MORE THAN ONE loaded input
  // (registry is name-keyed, so a plain lookup would silently pick one).
  // An `import` that resolves to one of these is an ambiguity error (§2);
  // a non-imported collision is tolerated (never consulted). Set by
  // pass.upass from the duplicate top_module_names in var.lnasts.
  static void set_ambiguous_units(absl::flat_hash_set<std::string> s) { ambiguous_units_ = std::move(s); }

protected:
  static inline std::vector<Pending_import>      pending_imports_;
  static inline absl::flat_hash_set<std::string> ambiguous_units_;

  // Resolve a live `import` call (the LiveHD docs):
  // cursor sits on the const "import" callee; binds `dst` (tuple form → pub
  // namespace bundle; `ln:` url → lambda tree-name string) or records a
  // pending import and leaves the call unfolded.
  void process_import_call(const std::string& dst);

  // The symbol table is the RUNNER's: one shared scope-aware table,
  // with every push/pop (function/block scopes, uncertain-arm marking) owned
  // by the runner. These accessors keep the many `st().` call sites short.
  Symbol_table&       st() { return *runner_st; }
  const Symbol_table& st() const { return *runner_st; }

  // Range bookkeeping outside the symbol table: a `range` LNAST node binds
  // its destination ref to a (start, end) pair. `end` may be the literal
  // pyrope `nil` to mean "open-ended" (slice runs to the source's last
  // index). process_tuple_get consults this map when the field operand is
  // a ref so it can fold string slicing like `x[1..]` and `x[1..=2]`.

  // Loop-migration (Step 1): per tuple-valued name, the ref each slot holds
  // when that slot is a RUNTIME scalar (no comptime value / sub-bundle, so the
  // bundle itself can't remember it). Keyed by tuple name → slot key
  // ("0","1",… positional, or the field name) → the source ref. Populated in
  // process_tuple_add, propagated on a ref-alias assign, and exposed via
  // provide_tuple_slot_ref so the runner can rewrite `t[i]` / `for x in t`
  // into a direct copy `dst = ref` (a tuple_get with a comptime index is a
  // comptime structural pick even when the picked VALUE is a runtime signal).

  // Typename of variables that were declared with an explicit `:Type`
  // annotation (`attr_set var typename 'Type'` in the lnast). Used by the
  // method-dispatch fallback so `p.method(args)` can resolve `method`
  // through `Type`'s bundle when the instance bundle alone doesn't carry
  // the method field.

  // Declared UNSIGNED bit-width per var, recorded by process_declare
  // from `declare(var, prim_type_uint(N) | prim_type_int(max,min≥0), …)`. Used
  // to coerce a known-negative comptime literal to its unsigned N-bit pattern
  // at the var's FIRST scalar write (`v:u8 = 0sb1001_0111` ⇒ 151), so
  // constprop's OWN folding of later reads (`v | 0xff`) sees the unsigned
  // value — not the raw signed literal. (Mirrors the attributes-side coercion
  // in tmp_fold, but here it lands in constprop's symbol table where its own
  // op-folding reads operands.) Signed/none-typed decls are not recorded.
  // Stores the declared MAX as a Dlop (for uN this is the N-bit all-ones
  // mask); the first-write coercion is `v & max`. No width/to_i.
  std::optional<std::string> pending_unsigned_overflow_msg_;

  // 2c-shortcircuit — `and`/`or` short-circuit (02-basics.md "Evaluation
  // order": "in `a and b`, `b` is not evaluated if `a` is false"). Since Pyrope
  // expressions have no side effects the ONLY observable consequence is at
  // compile time: an illegal operation inside an operand the logical fold never
  // needs must not be reported. `cassert(N == 0 or (N > 0 and (64 % N == 0)))`
  // with N==0 is legal Pyrope.
  //
  // Why a side table and not a poisoned nil VALUE: prp2lnast flattens an
  // expression tree into PEER SSA statements, so `%t = 64 % N` is walked long
  // before the enclosing `or` exists, and constprop's 2f-nil_diag invariant (a
  // nil reaching a constprop output must be REPORTED, never silently folded) is
  // about the VALUE plane. Keeping div/mod storing nothing preserves that
  // invariant verbatim; only the diagnostic's TIMING moves here.
  //
  // The tmp-vs-name split is the semantic line, not a heuristic: a `%` tmp IS
  // an operand sub-expression (skippable, 02-basics.md "Evaluation order"), a
  // NAMED dst IS a statement (`const z = 64 % N`), and "Statements are
  // evaluated one after another in program order" — a statement is never
  // skipped, so it still reports immediately.
  std::vector<std::optional<livehd::diag::Diagnostic>>          pending_illegal_;
  absl::flat_hash_map<std::string, absl::flat_hash_set<size_t>> poison_of_;

  // Park `d` against tmp `dst`; emit it right away when `dst` is a real name.
  void defer_or_emit_illegal(std::string_view dst, livehd::diag::Diagnostic d);
  // Carry every operand's parked ids onto `dst` so a deferral survives the
  // intervening ops (`mod` -> `eq` -> `log_and` in the fixture above).
  void propagate_poison(std::string_view dst, upass::Src_span src);
  // Drop the diagnostics parked against operands [from, src.size()) — the
  // operands a decisive `and`/`or` operand made unreachable.
  void discharge_poison(upass::Src_span src, size_t from);
  // Left-to-right decisive-operand scan for `and`/`or`. Stores the decided
  // result and returns true when an operand BEFORE the last one settles it.
  bool short_circuit_logical(std::string_view dst_name, upass::Src_span src, bool is_and);

  // Named type per var, recorded by process_declare when the declare's
  // type slot is a `ref(NAMED)` (a named type, e.g. `mut c:v_type = …`). At the
  // var's init bundle write, process_assign materializes NAMED's resolved bundle
  // (its default field values + per-field types) and overlays the init fields,
  // so `const v_type=(x:u3=nil, b:string="foo"); mut c:v_type=(x=3)` yields
  // c={x:3, b:"foo"}. NAMED may be declared via `type T=(…)` or `const T=(…)`;
  // both leave T's bundle in the symbol table.

  // Names declared with mode `reg` (incl. stage-synthesized regs).
  // Their reads are RUNTIME q reads (never fold through the symbol table)
  // and their stores are next-state din writes (never bound, never dropped):
  // Verilog `<=` semantics — a read after a write still sees the flop's q.

  // Names declared `mut`. classify_statement keeps a comptime init
  // store (`acc = <const>`) for these (not const/temps): if the mut is later
  // reassigned with a RUNTIME value inside a comptime-eliminated block (an
  // `if true {…}` arm or an unrolled loop iteration), the body is copied
  // verbatim (not SSA-versioned), so the in-block read emits a bare `acc` whose
  // only driver is this init — dropping it leaves it undriven. A mut that stays
  // comptime keeps a dead init that cprop/DCE then removes, so this is safe.

  auto current_bundle() { return st().get_bundle(current_text()); }

  // Bundle iff the cursor is on a ref. Returns nullptr otherwise — used by
  // marker-fold helpers that walk const/ref siblings.
  std::shared_ptr<Bundle const> current_ref_bundle() const {
    if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      if (auto b = st().get_bundle(current_text()); b) {
        return b;
      }
      // Inline-frame fallback: inside a spliced body every ref is tag-renamed
      // (`Person` → `inlN_Person`), but a global comptime binding — e.g. the
      // type tuple of `x does Person` (enum_types) — lives in the ST under
      // its raw name. Reads a lambda body may not see were already rejected
      // at parse time (semacheck lambda-visibility), so the raw lookup only
      // resolves legal lexical globals.
      const auto raw = lm->current_raw_text();
      if (raw != current_text()) {
        return st().get_bundle(raw);
      }
    }
    return nullptr;
  }

  Dlop current_pyrope_value() { return *Dlop::from_pyrope(current_text()); }

  // Declared facts read from the BINDING (the runner bake writes
  // mode/type_name/decl ranges at the declare node, before any store):
  upass::Mode decl_mode_of(std::string_view var) {
    // Detuple can declare a wire leaf without declaring its tuple root. Such
    // a field has no symbol-table binding or pending facts to consult. Keep
    // its driver even when it is constant: a preceding read still names the
    // wire, and dropping the store leaves generated Pyrope undriven.
    if (declared_wire_fields_.contains(var)) {
      return upass::Mode::wire_kind;
    }
    // Untyped dotted mut leaves can lose their root binding too. Their
    // constant defaults must survive for later conditional partial writes.
    if (declared_mut_fields_.contains(var)) {
      return upass::Mode::mut_kind;
    }
    if (bundle_key::is_single_level(var)) {
      const auto b = st().get_bundle(var);
      return b ? b->get_mode() : upass::Mode::unknown;
    }
    // A DOTTED field path -- a detupled `reg`/`wire` leaf (`flags.active`,
    // `io.a`). Do not ask Symbol_table::get_bundle for it: that API clones the
    // selected sub-bundle, while Bundle::get_bundle never lifts Entry.mode into
    // the clone's mode_ anyway. Besides making the field's storage class
    // invisible, that pointless clone sat on every dotted-store hot path.
    //
    // Before declared facts were consulted here,
    // every reg/wire guard that consumes this (process_store's "never
    // symbolically bind a reg/wire store", process_assign's twin, and
    // classify_statement_impl's "always emit a reg/wire store") silently never
    // fired for a tuple field. Two wrong things followed for a `reg` tuple: the
    // unconditional default store was dropped as dead, and a later read folded
    // to the value written THIS cycle instead of the flop's q.
    //
    // decl_facts is the single source of truth for "what was `name` declared
    // as" -- it splits "<root>.<field>" and reads the field Entry / the pending
    // dotted-decl stash, exactly as decl_unsigned_max_of already does for the
    // field's declared range. is_single_level is backtick-aware, so a quoted
    // identifier like `` `bht_d.valid` `` (slang's flattened struct fields
    // re-read from emitted Pyrope) stays ONE name -- never use find('.').
    const auto f = upass::decl_facts::lookup(st(), lm ? lm->get_lnast().get() : nullptr, var);
    return f ? f->mode : upass::Mode::unknown;
  }
  std::string decl_type_name_of(std::string_view var) {
    const auto b = st().get_bundle(var);
    return b ? std::string(b->get_type_name()) : std::string{};
  }
  // The declared MAX for an UNSIGNED int decl (min known ≥ 0); invalid Dlop
  // when unsigned-ness doesn't hold or nothing was declared.
  Dlop decl_unsigned_max_of(std::string_view var) {
    // Resolve via the shared decl_facts derivation so a dotted field path
    // (`x.a`) resolves to its FIELD's declared range, not just the bare-var "0"
    // slot — lets the overflow check apply to field writes too (review cat 3).
    const auto f = upass::decl_facts::lookup(st(), lm ? lm->get_lnast().get() : nullptr, var);
    if (!f || !f->range_max || !f->range_min) {
      return Dlop();
    }
    if (f->range_min->is_negative() || f->range_max->is_negative()) {
      return Dlop();  // signed/none-typed: the unsigned positive-overflow check does not apply
    }
    return *f->range_max;
  }

  void check_unsigned_positive_overflow(std::string_view lhs, const Dlop& value);

  // A field/array-element write `x.a = v` / `b[i] = v` must not change the
  // destination's kind (Pyrope: a variable's type cannot change). The field's
  // established kind is its current comptime value's kind (string vs integer);
  // a string-into-int or int-into-string write is a compile error. Generalizes
  // the scalar assign-type-mismatch rule to field/array stores (review cat 3).
  // No-op when either side's kind is not comptime-known.
  void check_field_store_kind(std::string_view field_key, const Dlop& value);

  // Dotted `wire` field declares seen this file walk (`declare(io.a,…,wire)`,
  // the runner detupler's split of `wire io:(a:…, o:…)`). The runner's declare
  // bake DROPS their facts when the root was never declared (detuple removed
  // it), and constprop never binds their runtime stores — so these fields have
  // no bundle entry to inspect at the file-scope pop. This set is the
  // declared-field enumeration for the unset-unused-field warning: a member
  // never in st().field_touched is declared but never set and never used.
  // Cleared at each file-scope pop (per-unit state).
  absl::flat_hash_set<std::string> declared_wire_fields_;
  // Storage facts for untyped mutable leaves with no declared tuple root.
  absl::flat_hash_set<std::string> declared_mut_fields_;

  // Record an explicit non-nil field store into st().field_touched (the
  // unset-unused-field warning's "was set" evidence). See the .cpp.
  void record_field_write(std::string_view dst_name, upass::Src_span src);

  // First-touch source span per assignable name. The unset-unused-field warning
  // fires at block-pop time (process_stmts_post), where current_span() has run
  // off the end of the walk and would point at the closing brace, not the
  // declaration. Recording the earliest resolvable span each name is seen at
  // (declare / store target / tuple read) lets that warning point at the real
  // source line. Keyed by the touched name as written: a top-level var (`io`) or
  // the exact dotted field path of a per-field seed store (`io.in = nil`), so the
  // warning can look up the field path first and fall back to its enclosing var.
  absl::flat_hash_map<std::string, livehd::diag::Span> var_spans_;
  // Remember `var`'s span the first time it is seen with a resolvable location.
  void                                                 note_var_span(std::string_view var);

  // Local replacement for the deleted runner_type_query_fn seam:
  // inferred scalar KIND off the binding + declared integer ENVELOPE from
  // the shared decl-facts derivation.
  upass::uPass::Scalar_type_query scalar_type_query_of(std::string_view name) {
    upass::uPass::Scalar_type_query q;
    if (const auto b = st().get_bundle(name); b && !(b->has_named_top() || b->unnamed_top_count() > 1)) {
      upass::Kind k = b->get_value_kind();
      if (k == upass::Kind::unknown) {
        k = b->get_entry(bundle_path::of_string("0")).kind;
      }
      switch (k) {
        case upass::Kind::integer: q.kind = Io_kind::integer; break;
        case upass::Kind::boolean: q.kind = Io_kind::boolean; break;
        case upass::Kind::string : q.kind = Io_kind::string; break;
        default                  : break;
      }
    }
    if (const auto f = upass::decl_facts::lookup(st(), lm ? lm->get_lnast().get() : nullptr, name); f && f->has_type_spec) {
      if (q.kind == Io_kind::none) {
        q.kind = upass::decl_facts::io_kind_from_num(f->kind, f->range_max || f->range_min);
      }
      q.range_max = f->range_max;
      q.range_min = f->range_min;
      q.annotated = f->range_max.has_value() || f->range_min.has_value();
    }
    return q;
  }

  // True when `name` is (part of) a declared OUTPUT of the unit under fold
  // (io_meta is populated by the SSA upass before constprop runs). Outputs are
  // the unit's boundary contract: their stores must always materialize (see
  // classify_statement_impl). A tuple-typed output is FLATTENED into dotted
  // leaves by the SSA upass, so `io_meta().outputs` holds `p.first`, `p.second`
  // — match a store to a flattened leaf (`name == oe.name`) as well as a write
  // to the whole tuple / a scalar output (their first levels agree). Without the
  // leaf match a *constant* store to a tuple-output leaf is silently dropped (a
  // computed store survives only because a downstream read demand-re-emits it).
  bool is_io_output(std::string_view name) const {
    const auto& ln = lm ? lm->get_lnast() : nullptr;
    if (!ln) {
      return false;
    }
    const auto root = Bundle::get_first_level(name);
    for (const auto& oe : ln->io_meta().outputs) {
      if (oe.name == name || Bundle::get_first_level(oe.name) == root) {
        return true;
      }
    }
    return false;
  }

  // Push-form operand value. Mirrors current_prim_value: the
  // cross-pass fold override wins (wrap/sat narrowed values, attr-derived
  // tmps — all of which land on the table),
  // then a scalar bundle flattens, then the stored trivial. Dlop operands
  // carry their parsed value in the resolver's make_const bundle.
  // A var modified under an uncertain if-arm reads as INVALID here:
  // Symbol_table::leave_scope invalidates its trivial on scope-exit (it is a
  // runtime-divergent mux of the arm writes), so value folds skip it and the
  // ref stays for tolg to wire the real producer.
  Dlop operand_value(const upass::Operand& o) {
    if (!o.name.empty()) {
      // Cross-pass folds land on the table — read it directly.
      if (auto b = st().get_bundle(o.name); b && b->is_scalar()) {
        if (auto bv = b->lone_trivial(); !bv.is_invalid()) {
          return bv;
        }
      }
      return st().get_trivial(o.name);
    }
    return o.bundle ? o.bundle->lone_trivial() : Dlop();
  }

  // 1i comb-inliner: true when any operand is a RUNTIME placeholder — an inliner
  // nil-seed (Symbol_table::nil_seeded): a single-output comb's runtime-valued
  // result, held in the symbol table as a nil (or, once it flows through an op
  // kept by this same guard, as an unset/invalid slot) because its real driver
  // is a kept structural op that tolg wires up. Such an operand carries NO
  // comptime value, so an operator over it CANNOT fold; the caller must KEEP the
  // op structural via keep_runtime_seed (no fold, no nil-result diagnostic),
  // exactly as it does for a plain runtime io input. A seeded var that DID fold
  // to a real value (e.g. a comptime-arg call) is non-nil/non-invalid here, so
  // it still folds normally. Genuine user nils are caught earlier by
  // report_nil_operand; only the inliner's seeds reach a fold template as a
  // "legal" nil. Template bodies are exempt (they fold nil placeholders for
  // unbound params, realized at the call site — mirrors report_nil_operand).
  bool has_runtime_seed_operand(upass::Src_span src) {
    if (in_template_body()) {
      return false;
    }
    for (const auto& o : src) {
      if (o.name.empty() || !st().nil_seeded.contains(std::string(o.name))) {
        continue;
      }
      const auto v = operand_value(o);
      if (v.is_nil() || v.is_invalid()) {  // seeded operand with no foldable value → runtime placeholder
        return true;
      }
    }
    return false;
  }

  // Keep an op structural because an operand is a runtime comb-result placeholder
  // (has_runtime_seed_operand). The result is itself a runtime placeholder, so
  // mark it nil-seeded too: this propagates the "cannot fold, drives a real
  // wire" status down an operator chain, and lets the verifier discharge a
  // cassert over it (it has no comptime value to check — same as the nil it
  // folded to before this fix). No value is stored: storing a nil here would
  // make a downstream `if (<this>) {…}` trip the runner's nil-condition error.
  upass::Vote keep_runtime_seed(std::string_view dst) {
    if (!dst.empty()) {
      st().nil_seeded.insert(std::string(dst));
    }
    return upass::Vote::keep;
  }

  // Push-form fold templates (the cursor-walking originals below die with
  // the cursor-walking originals).
  // report_nil (2f-nil_diag): true ONLY for genuine arithmetic ops (+ - * / %)
  // — a nil RESULT there (from non-nil operands, e.g. a degenerate width) is an
  // illegal operation worth a compile error. A nil OPERAND is rejected up front
  // by report_nil_operand in every template below (it is illegal in any
  // non-`==`/`!=` op), so result-nil only ever fires on non-nil-operand cases.
  template <typename F>
  upass::Vote push_nary(std::string_view dst, upass::Src_span src, F op, bool report_nil = false) {
    if (dst.empty() || src.empty()) {
      return upass::Vote::keep;
    }
    propagate_poison(dst, src);  // 2c-shortcircuit: a deferred illegal op rides the operand chain
    if (report_nil_operand(src)) {
      return classify_vote();
    }
    if (has_runtime_seed_operand(src)) {
      return keep_runtime_seed(dst);  // runtime comb result → keep structural, do not fold to nil
    }
    Dlop r = operand_value(src[0]);
    if (!is_numeric(r)) {
      return upass::Vote::keep;
    }
    for (size_t i = 1; i < src.size(); ++i) {
      auto operand = operand_value(src[i]);
      if (!is_numeric(operand)) {
        return upass::Vote::keep;
      }
      op(r, operand);
    }
    if (!r.is_invalid() && !(report_nil && report_arith_nil(r))) {
      store_trivial(dst, r);
    }
    return classify_vote();
  }
  // nil_operand_error=false for the LOGICAL combinators (`and`/`or`): a nil
  // operand there is NOT an error — nil propagates (the op keeps, unresolved),
  // which is the verifier's cassert/attribute-discharge path (`cassert(x.[debug]
  // and …)` over an unset/deferred attr). Hard data ops (mod) keep it true.
  template <typename F>
  upass::Vote push_binary_passthrough(std::string_view dst, upass::Src_span src, F op, bool report_nil = false,
                                      bool nil_operand_error = true) {
    if (dst.empty() || src.size() < 2) {
      return upass::Vote::keep;
    }
    propagate_poison(dst, src);  // 2c-shortcircuit
    if (nil_operand_error && report_nil_operand(src)) {
      return classify_vote();
    }
    if (has_runtime_seed_operand(src)) {
      return keep_runtime_seed(dst);  // runtime comb result → keep structural, do not fold to nil
    }
    Dlop n1 = operand_value(src[0]);
    Dlop n2 = operand_value(src[1]);
    if (!is_numeric(n1) || !is_numeric(n2)) {
      return upass::Vote::keep;
    }
    Dlop r = op(n1, n2);
    if (!r.is_invalid() && !(report_nil && report_arith_nil(r))) {
      store_trivial(dst, r);
    }
    return classify_vote();
  }
  // N-ary logical reduce for `and`/`or` (both are n-ary ops — `a in (x,y,z)`
  // lowers to a single `log_or(a==x, a==y, a==z)`, and a multi-RHS match arm to
  // one `log_or`). Left-folds `op` over EVERY operand; the binary form above
  // silently dropped operands past the second. Folds only when all operands are
  // known numerics — a nil/unknown operand is not an error (it keeps, unresolved,
  // the cassert/attribute-discharge path), matching the binary `and`/`or`.
  template <typename F>
  upass::Vote push_nary_passthrough(std::string_view dst, upass::Src_span src, F op) {
    if (dst.empty() || src.size() < 2) {
      return upass::Vote::keep;
    }
    propagate_poison(dst, src);  // 2c-shortcircuit
    if (has_runtime_seed_operand(src)) {
      return keep_runtime_seed(dst);  // `and`/`or` over a runtime comb result → keep structural
    }
    Dlop acc = operand_value(src[0]);
    if (!is_numeric(acc)) {
      return upass::Vote::keep;
    }
    for (size_t i = 1; i < src.size(); ++i) {
      Dlop n = operand_value(src[i]);
      if (!is_numeric(n)) {
        return upass::Vote::keep;
      }
      acc = op(acc, n);
      if (acc.is_invalid()) {
        return upass::Vote::keep;
      }
    }
    store_trivial(dst, acc);
    return classify_vote();
  }
  // Ordering comparisons (`<`, `<=`, …). A nil operand is rejected by
  // report_nil_operand (ordering a nil walks payload-less bits in three_way_cmp
  // and yields a garbage Less/Greater/Equal — and per 07-typesystem.md nil may
  // not feed a non-`==`/`!=` op anyway). Behaviourally identical to
  // push_binary_passthrough's defaults (report_nil=false, nil_operand_error=true);
  // this named wrapper keeps the comparison call sites self-documenting.
  template <typename F>
  upass::Vote push_binary_compare(std::string_view dst, upass::Src_span src, F op) {
    return push_binary_passthrough(dst, src, std::move(op));
  }
  // nil_operand_error=false for logical `not`: a nil operand propagates (keeps)
  // for the cassert/attribute-discharge path, same as push_binary_passthrough.
  template <typename F>
  upass::Vote push_unary(std::string_view dst, upass::Src_span src, F op, bool nil_operand_error = true) {
    if (dst.empty() || src.empty()) {
      return upass::Vote::keep;
    }
    propagate_poison(dst, src);  // 2c-shortcircuit
    if (nil_operand_error && report_nil_operand(src)) {
      return classify_vote();
    }
    if (has_runtime_seed_operand(src)) {
      return keep_runtime_seed(dst);  // runtime comb result → keep structural, do not fold to nil
    }
    Dlop r = operand_value(src[0]);
    if (!is_numeric(r)) {
      return upass::Vote::keep;
    }
    op(r);
    if (!r.is_invalid()) {
      store_trivial(dst, r);
    }
    return classify_vote();
  }
  template <typename F>
  upass::Vote push_reduction(std::string_view dst, upass::Src_span src, F op) {
    if (dst.empty() || src.empty()) {
      return upass::Vote::keep;
    }
    propagate_poison(dst, src);  // 2c-shortcircuit
    if (report_reduction_nonint(src)) {  // foo must be an integer/boolean
      return classify_vote();
    }
    if (report_nil_operand(src)) {
      return classify_vote();
    }
    if (has_runtime_seed_operand(src)) {
      return keep_runtime_seed(dst);  // runtime comb result → keep structural, do not fold to nil
    }
    Dlop v = operand_value(src[0]);
    if (!is_numeric(v)) {
      return upass::Vote::keep;
    }
    Dlop r = op(v);
    if (!r.is_invalid()) {
      store_trivial(dst, r);
    }
    return classify_vote();
  }

  auto current_prim_value() const {
    if (is_type(Lnast_ntype::Lnast_ntype_ref)) {
      auto name = current_text();
      // cross-pass folds (wrap/sat narrowing on call-dst tmps,
      // attr_get results, `is`) land on the table now — no seam read.
      // Single-entry bundle: a parenthesized scalar `(expr)` lowers to a
      // 1-element tuple_add (e.g. `!(p is yy)`); flatten to its lone value so
      // unary/nary ops fold over it (mirrors process_eq_ne_impl::resolve).
      if (auto b = st().get_bundle(name); b && b->is_scalar()) {
        if (auto bv = b->lone_trivial(); !bv.is_invalid()) {
          return bv;
        }
      }
      const auto v = st().get_trivial(name);
      return v;  // may be invalid — caller's foldable() check short-circuits.
    }
    I(is_type(Lnast_ntype::Lnast_ntype_const));
    return *Dlop::from_pyrope(current_text());
  }

  // Predicates for the standard "is this value foldable?" guard. `is_numeric`
  // allows X-bit unknowns through (n-ary bitwise ops propagate `?` bits);
  // `foldable` is the strict version used everywhere else.
  static bool is_numeric(const Dlop& v) { return !v.is_invalid() && !v.is_string(); }
  static bool foldable(const Dlop& v) { return is_numeric(v) && !v.has_unknowns(); }

  // True while folding a deferred-template body (Lnast::is_template — an
  // extracted lambda with unbound params/var-args, stamped by func_extract).
  // There, unbound params fold nil-derived placeholder values, so value-level
  // diagnostics (descending range, concat overlap, …) would be optimization
  // artifacts, not user mistakes — the genuine error resurfaces when the body
  // is realized (inlined/specialized) at a real call site. Fully-typed
  // extracted bodies are NOT exempt: whatever folds there is a real
  // compile-time fact.
  bool in_template_body() const {
    const auto& ln = lm->get_lnast();
    return ln && ln->is_template();
  }

  // Type-agnostic structural identity: same base+extra+size, but type may
  // differ. Used by process_eq_ne to fold `(v != 0) == 0sb?` (Boolean unknown
  // vs Integer unknown with identical bit patterns) to known-true. Dlop's
  // same_repr requires matching `type`, so it can't catch this case.
  static bool same_bits_ignore_type(const Dlop& a, const Dlop& b) {
    if (a.is_invalid() || b.is_invalid()) {
      return false;
    }
    if (a.size != b.size) {
      return false;
    }
    for (int i = 0; i < a.size; ++i) {
      if (a.base()[i] != b.base()[i]) {
        return false;
      }
      if (a.extra()[i] != b.extra()[i]) {
        return false;
      }
    }
    return true;
  }

  // Strip the single-quote wrapping `Lconst::to_pyrope` adds around string
  // values so the bare contents can be re-parsed or compared.
  static std::string strip_pyrope_quotes(std::string s) {
    if (s.size() >= 2 && s.front() == '\'' && s.back() == '\'') {
      s = s.substr(1, s.size() - 2);
    }
    return s;
  }

  // Apply a (start, end) bit-slice range to `value` and return the extracted
  // bits packed LSB-first. `end` may be `nil` for an open-ended `lo..` slice
  // (lowered via sra_op); a concrete `hi >= lo` lowers via get_mask_op with
  // the closed mask. Returns invalid when bounds are not folded integers.
  // Non-static: emits a negative-index / descending-range compile error
  // (via lm's span + in_template_body gate) before the degenerate fold.
  Dlop apply_range_mask(const Dlop& value, const Dlop& start, const Dlop& end);

  // Single-shot "store result only when the value actually changed".
  // The has_trivial/get_trivial!=/set dance was repeated at every fold site;
  // centralising it kills a bug-prone pattern.
  //
  // The same-value skip is only sound in STRAIGHT-LINE code. Inside an
  // uncertain if-arm the write is a semantic (re)definition even when the
  // value coincides with the stored trivial: the stored trivial may be a STALE
  // pre-branch constant (the SSA carry-in `d = d___ssa_N` redefines the base
  // to runtime, but a no-bundle/no-trivial ref rhs leaves the old trivial in
  // place), and st().set is what fires record_uncertain_modification — skipping
  // it means leave_scope never invalidates the var, so a post-if read
  // resurrects the stale constant and silently drops the mux (an in-arm
  // `d = 0` matching the `mut d = 0` declare-init miscompiled `v_o = d` to 0).
  // Write through under uncertainty so the modification is always recorded.
  void store_trivial(std::string_view name, const Dlop& v) {
    if (!st().has_trivial(name) || !st().get_trivial(name).same_repr(v) || st().in_uncertain_scope()) {
      st().set(name, v);
    }
  }
  void store_trivial(std::string_view name, const spool_ptr<Dlop>& v) { store_trivial(name, *v); }

  template <typename F>
  inline void process_nary(F op);

  template <typename F>
  inline void process_binary(F op);

  // Variant for ops whose Dlop kernel propagates unknowns itself (lt_op etc).
  template <typename F>
  inline void process_binary_passthrough(F op);

  template <typename F>
  inline void process_unary(F op);

  template <typename F>
  inline void process_reduction(F op);
  template <bool Negate>
  upass::Vote process_eq_ne_impl(std::string_view dst_name, upass::Src_span srcs);

  void fold_does(const std::string& dst);
  void fold_has(const std::string& dst);
  void fold_case(const std::string& dst);

  // Type-aware `does`/`equals`. A resolved operand carries its scalar
  // KIND plus, for integers, a (max,min) ENVELOPE (with explicit unbounded
  // flags) and — when it has a concrete value — the literal/folded Dlop used
  // to coerce a scalar into a single-positional bundle for the structural
  // (tuple) path. `bundle` is set only for real tuples.
  struct Does_operand {
    // `clock`/`reset`: the `Clock`/`Reset` types (distinct basic types, docs
    // 07-typesystem: `Clock does Bool` is false).
    enum class Kind : uint8_t { integer, boolean, string, tuple, nil, unknown, clock, reset, clear };
    Kind                          kind    = Kind::unknown;
    bool                          max_inf = false;  // envelope max is +∞
    bool                          min_inf = false;  // envelope min is −∞
    Dlop                          max;
    Dlop                          min;
    bool                          has_value = false;
    Dlop                          value;   // valid when has_value
    std::shared_ptr<Bundle const> bundle;  // set when kind==tuple
    // The TABLE name the bundle was resolved under (Bundle::name is
    // gone); resolve_field_operand's dotted declared-type query keys on it.
    std::string                   name;
  };
  // Resolve the `does`/`equals`/`case` operand at the current cursor (a ref or
  // const). nullopt when undecidable this walk (defer the fold).
  std::optional<Does_operand>        resolve_does_operand();
  // Build a scalar Does_operand from a declared type query plus an optional
  // folded value (shared by the ref-operand and per-field paths).
  static Does_operand                build_scalar_operand(const upass::uPass::Scalar_type_query& q, const Dlop& folded);
  // Resolve one named/positional field of a bundle to a Does_operand for the
  // per-field type check: declared type via the dotted query
  // (`bundle.field`), value via the bundle entry, sub-bundle for nested tuples.
  // `declared_only` (used by the per-field type check) returns nullopt for a
  // scalar field with NO explicit declared type — an untyped field imposes no
  // type constraint (`m1 does (a:u32)` passes; `s case (a=0)` stays a value
  // pattern), so the check runs only when BOTH sides are declared-typed.
  std::optional<Does_operand>        resolve_field_operand(std::string_view base, const Bundle& b, std::string_view field,
                                                           bool declared_only);
  // Decode a primitive type token (`u32`/`s8`/`int`/`bool`/`string`/…) in
  // operand position to its kind+envelope. Returns nullopt if `name` is not a
  // type token.
  static std::optional<Does_operand> decode_prim_type_token(std::string_view name);
  // Build a one-entry positional bundle {0: value} so a scalar operand can take
  // the structural path against a real tuple (`(100,30) does 30`).
  static std::shared_ptr<Bundle>     single_positional_bundle(const Dlop& v);
  // Tri-state kind+envelope `a does b` for two NON-tuple operands. nullopt =
  // undecidable.
  static std::optional<bool>         scalar_does(const Does_operand& a, const Does_operand& b);
  // Tri-state `a does b` for any two resolved operands: structural (tuple)
  // path when a side is a real tuple (plus per-field type checks), else
  // scalar_does. nullopt = undecidable. `equals` is this both ways.
  std::optional<bool>                compute_does(const Does_operand& a, const Does_operand& b);

  // The actual-collection moved to the runner-owned resolver
  // (upass/core/call_resolver.hpp); the alias keeps every consumer
  // (inliner binding, cell folds, import handling) source-compatible.
  using Call_actual = upass::call_resolver::Call_actual;

  static inline absl::flat_hash_map<std::string, std::shared_ptr<Lnast>> function_registry;

  std::optional<Dlop>                     resolve_current_scalar() const;
  std::optional<std::vector<Call_actual>> collect_call_actuals();
  // `std.clog2(x)`: fold Verilog `$clog2` of a positive comptime integer into
  // `dst`; x <= 0 or a runtime x is a compile error.
  void fold_std_clog2(std::string_view dst, const std::optional<std::vector<Call_actual>>& actuals);

  // Direct-cell call dispatch: `__sum(a, b)`, `__hotmux(c0, v0, c1, v1, …)`, etc.
  // Maps cell names (without the `__` prefix) to Ntype_op kernels and folds
  // when all positional actuals are foldable constants. Returns true when
  // dst was assigned a result; false when the fname is not a recognized
  // cell or arguments aren't comptime.
  bool try_eval_cell_call(std::string_view dst, std::string_view fname, const std::vector<Call_actual>& actuals);
  // `__op(...)` basic gates are ordinary calls (qa.md Appendix §8): every
  // argument is named with the cell's LGraph pin name unless a call naming
  // exception applies (a single-pin gate, a bare variable spelling a pin).
  // Emits the diagnostic and returns true when the call violates that.
  bool check_gate_call_binding(std::string_view fname, const std::vector<Call_actual>& actuals);

  // Unlimited-sink mux / hotmux / lut cells: pins are named (`s`, `p1`, …) or
  // positional, so map each actual onto its sink pid and delegate to the
  // matching Dlop kernel (which folds unknown selector/address bits too).
  bool try_eval_mux_cell_call(std::string_view dst, std::string_view op, const std::vector<Call_actual>& actuals);

  // Sum cell folding: pin a (pid 0) adds, pin b (pid 1) subtracts (no plain
  // positional add, so it can't share the generic per-op flatten path).
  bool try_eval_sum_cell_call(std::string_view dst, const std::vector<Call_actual>& actuals);
};

// Plugin registration lives in upass_constprop.cpp to avoid duplicate
// construction when multiple TUs include this header.
