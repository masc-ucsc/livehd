// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "bundle.hpp"
#include "hlop/dlop.hpp"
#include "str_tools.hpp"

class Lnast;

class Symbol_table {
public:
  // Function: hard barrier — name lookup never crosses (callee can't see caller).
  // Block:    transparent — bare-`x = …` walks outward to find the nearest mut.
  // Always / Conditional: legacy categories used by hardware-style scoping;
  //   treated as transparent walk-through, same as Block.
  enum class Scope_type { Function, Block, Always, Conditional };
  struct Scope {
    Scope(Scope_type _type, std::string_view _func_id, std::string_view _scope) : type(_type), func_id(_func_id), scope(_scope) {}

    Scope_type type;
    std::string func_id;
    std::string scope;  // 0.0.1 ...
    std::vector<std::string> declared;
    absl::flat_hash_map<std::string, std::shared_ptr<Bundle>> varmap;  // field, value, path_scope (case-sensitive)
    Scope* parent{nullptr};
    int depth{-1};  // index in `stack` while active, else -1
    // Set by the caller (constprop's process_stmts) when this scope is the
    // body of an if-arm whose condition is not a comptime-known true/false.
    // On leave_scope, every var listed in modified_under_uncertainty is
    // invalidated in its declaring scope so the unknown side-effects of the
    // arm don't leak out. See record_uncertain_modification().
    bool uncertain_cond{false};
    // Variable or field paths modified inside this uncertain arm, invalidated
    // on leave_scope. Field precision matters: a conditional write to `p.a`
    // must not erase a definite value already established for sibling `p.b`.
    // A SET, not a vector: record_uncertain_modification dedups on every set()
    // inside the arm, and a linear vector scan there was O(writes^2) per arm
    // (string compares) on big always-blocks. Order does not matter (each entry
    // is invalidated independently on exit).
    absl::flat_hash_set<std::string> modified_under_uncertainty;
  };

  static inline Dlop invalid_lconst{};  // default Dlop is Type::Invalid

  Symbol_table() = default;
  Symbol_table(const Symbol_table&) = delete;
  Symbol_table& operator=(const Symbol_table&) = delete;

  // Active scope chain: innermost at back(). Pointers refer into scope_storage.
  std::vector<Scope*> stack;
  // This unit will be retried after an import publishes its values.
  bool import_pending = false;

  void function_scope(std::string_view func_id);
  // Push a block scope keyed by `key` (e.g. an LNAST nid hash). Re-entering
  // the same `key` on a subsequent iteration restores the same Scope object,
  // so per-iteration state (declarations, values) persists across the upass
  // fixed-point loop. Returns the Scope that was pushed.
  Scope* block_scope(uint64_t key);
  std::shared_ptr<Bundle> leave_scope();  // output bundle only when leaving function scope

  // Mark the current (innermost) scope as the body of an uncertain-cond
  // if-arm. Caller is constprop's process_stmts; the runner notifies it via
  // notify_uncertain_arm before descending into the arm. On leave_scope of
  // an uncertain scope, every var modified inside is invalidated in its
  // declaring scope.
  void mark_current_uncertain();

  // Register `name` as written under the current uncertain scope WITHOUT the
  // write actually being walked. Same effect as an ordinary store inside an
  // uncertain if-arm: leave_scope invalidates it in its declaring scope.
  //
  // Exists for `tick`, whose body is emitted VERBATIM rather than folded (see
  // uPass_runner::tick_uncertain_body). A tick body may poke and peek DUT
  // instance ports, which upass has no model for, so walking it would raise
  // spurious errors — but its writes still have to invalidate, or a variable
  // captured in the loop keeps its stale pre-loop value. No-op when no active
  // scope is uncertain.
  void note_uncertain_write(std::string_view name) { record_uncertain_modification(name); }

  // True when any active scope is an uncertain if-arm — i.e. the statement
  // being processed is not guaranteed to execute. A RUNTIME-rhs
  // write under uncertainty must invalidate the lhs's stale comptime value
  // (comptime writes get this via record_uncertain_modification; runtime
  // writes never touch the varmap, so the caller checks this explicitly).
  [[nodiscard]] bool in_uncertain_scope() const { return !uncertain_depth_.empty(); }

  // How many active scopes are uncertain. `in_uncertain_scope` alone cannot
  // answer "is THIS statement's guard runtime", only "is anything enclosing it
  // runtime" — a comptime `break` inside a comptime `if` nested in a runtime
  // `if` reads as uncertain either way. A caller that snapshots this count at a
  // known point (e.g. loop-iteration entry) and compares later sees only the
  // scopes entered SINCE.
  [[nodiscard]] std::size_t uncertain_scope_count() const { return uncertain_depth_.size(); }

  // True when `var` is declared in an ENCLOSING scope (not the innermost
  // active one) — i.e. writing it here mutates an outer variable from inside a
  // nested block (`if true { acc = … }`, a loop iteration). Such a write is NOT
  // SSA-versioned (block bodies are copied verbatim), so a RUNTIME-rhs write
  // must invalidate the lhs's stale comptime value just like the uncertain-arm
  // case — otherwise reads after the block fold to the pre-block constant.
  [[nodiscard]] bool is_enclosing_scope_var(std::string_view var) const {
    const auto* decl = find_decl_scope(var);
    return decl != nullptr && !stack.empty() && decl != stack.back();
  }

  // True when a write to `var` here is CONDITIONAL relative to its
  // declaration: an uncertain if-arm opened since (the temp of an `if`/`match`
  // expression, written once per arm).
  [[nodiscard]] bool is_conditional_write(std::string_view var) const { return crosses_uncertain_scope(find_decl_scope(var)); }

  bool var(std::string_view key);
  // Declaration pre-step binding: empty bundle, no "0" slot (see impl).
  bool declare_bare(std::string_view var);

  // Declared facts for a DOTTED path whose field entry does not
  // exist yet (`type_spec(inl1_ar.x, u3)` before the argument store). The
  // runner stashes at the bake, applies+erases at the field's first write;
  // readers (lookup_type_info_bundle) consult it for not-yet-applied paths.
  // Fact-only ENTRIES cannot be minted in the varmap — a valueless entry
  // reads as a runtime poison claim downstream — hence this side slot.
  struct Pending_decl {
    upass::Kind kind{upass::Kind::unknown};
    upass::Mode mode{upass::Mode::unknown};
    Dlop decl_max;
    Dlop decl_min;
    bool comptime{false};
  };
  absl::flat_hash_map<std::string, Pending_decl> pending_decl_facts;
  // Reverse index: root var name → the full pending_decl_facts keys (root.field)
  // stashed under it. leave_scope() uses it to drop a scope's still-unapplied
  // field facts in O(scope vars) when their root goes out of write-scope —
  // without rescanning the whole stash. Keeps apply_pending_field_facts O(N)
  // total (the stash never accumulates dead entries). May hold stale keys
  // (already applied, or re-stashed): erasing a missing key is a harmless no-op.
  absl::flat_hash_map<std::string, std::vector<std::string>> pending_keys_by_root;

  // The fields DECLARED with a type (a dotted declare the runner bakes: a
  // named-type tuple split into its fields, `mut p:Pkt`), by root then field
  // path. A value written into one keeps the declared envelope (see set);
  // any other field envelope only rode in on a value. Transient; cleared
  // with the stash.
  absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>> typed_fields;

  // Extraction origin: tuple_get dst tmp → "src.field" path. The
  // runner's declare/type_spec bake back-flows per-field declared facts to
  // the SOURCE field through this (the typed-tuple-literal lowering types
  // the extraction tmp, not the field). Transient; cleared with the stash.
  absl::flat_hash_map<std::string, std::string> tget_origin;
  // Runtime-indexed element read: tuple_get dst tmp → the ARRAY it reads one
  // entry of (`q[i]`, `i` not a compile-time value). No field path names the
  // entry, so tget_origin cannot; the element's declared facts are the array's
  // `__elem_*` attrs (decl_facts::lookup_operand), exactly what a constant
  // index reads. Transient; cleared with the stash.
  absl::flat_hash_map<std::string, std::string> tget_array_elem;
  // Names whose CONDITIONAL writes (the arms of an `if`/`match` expression's
  // temp) did not all copy one origin: none of them may record it
  // (uPass_constprop::note_copy_origin). Transient; cleared with the stash.
  absl::flat_hash_set<std::string> origin_poisoned;

  // Value range {min, max} of each integer OUTPUT of a Sub instance, by
  // handle, then port (the runner's stash_sub_instance_port_facts; copied to a
  // user-visible alias of the handle with the pending facts). A range only,
  // never a declared type: pending_decl_facts deliberately leaves a SIGNED
  // output unclaimed (an `unsigned(inst.sval)` reinterpret is not
  // materialized on an instance read), yet the port still bounds the value
  // for the overflow checks (upass.bitwidth, argument binding). Transient;
  // cleared with the stash.
  using Port_range = std::pair<Dlop, Dlop>;
  absl::flat_hash_map<std::string, absl::flat_hash_map<std::string, Port_range>> sub_output_ranges;
  // The one output port of a SINGLE-output Sub instance, by handle (the
  // runner's stash_sub_instance_port_facts; copied to a user-visible alias of
  // the handle with the pending facts). The handle IS that output
  // (06-functions: a single-output result auto-unwraps), so a cast of the bare
  // handle reads `handle.<port>`'s declared facts. Transient; cleared with the
  // stash.
  absl::flat_hash_map<std::string, std::string> single_output_port;
  // The integer outputs of a Sub instance whose port DECLARES no range (an
  // untyped `mod` output, `-> (o)`), by handle: nothing at the call site bounds
  // what they carry, so a read of one is an unknown-range value that may not
  // fit a narrower typed destination (user ruling 2026-09-28 (21)). The runner
  // marks such a read in wide_values. Copied to a user-visible alias of the
  // handle with the pending facts. Transient; cleared with the stash.
  absl::flat_hash_map<std::string, absl::flat_hash_set<std::string>> opaque_sub_outputs;
  // Every output port name (flattened, `cmd.op`) of a Sub instance, by handle:
  // a read of any other field of the handle is absent (`unknown-field`), even
  // where nothing reads the value. Copied to a user-visible alias of the
  // handle with the pending facts. Transient; cleared with the stash.
  absl::flat_hash_map<std::string, std::vector<std::string>> sub_output_names;
  // The ELEMENT range of a SINGLE-output Sub instance whose output is an ARRAY
  // (`-> (rows:[2]U8)`), by handle: `h[k]` reads lane k of that output, never
  // the handle's own whole-port scalar slot (which `h[0]` used to alias).
  // Invalid bounds when the element is not a known integer. Copied to a
  // user-visible alias of the handle with the pending facts. Transient;
  // cleared with the stash.
  absl::flat_hash_map<std::string, Port_range> sub_array_output_elems;
  // How a diagnostic names a Sub call-result handle that is a compiler temp
  // (`%y_0` for `a + cmp(a=a, b=b)`): `cmp(…).lt` (the runner's
  // stash_sub_instance_port_facts). Transient; cleared with the stash.
  absl::flat_hash_map<std::string, std::string> call_result_label;
  // The callee (as the call spelled it) whose INLINED result a compiler temp
  // holds (`%y_0` for `(y, x) = dox(a=3)`), so an absent-field read on it --
  // a destructure slot that matches no output -- names the call, not the
  // temp. Transient; cleared with the stash.
  absl::flat_hash_map<std::string, std::string> call_result_callee;
  // Typed names written (upass.bitwidth) with a value whose range nothing
  // derived (a concat awaiting its lane widths, an opaque call result): the
  // overflow check could not judge that write, so the declared type is not a
  // sound read range for the name any more. Consumers that bound a read by its
  // declared type (bitwidth, the runner's wrap/sat, cast and argument checks)
  // skip these. Base names. Transient; cleared with the stash.
  absl::flat_hash_set<std::string> unchecked_typed;
  // Typed names that may hold any pattern of their type's bits: `wrap` wrote
  // them, or a register powers on with unknown bits. For a type that is not a
  // whole bit window (`Unsigned(max=4)`: 0 to 7) a read is bounded by the bits
  // only. Base names. `bits_only_all` puts every name in the set. Transient.
  absl::flat_hash_set<std::string> bits_only_typed;
  bool bits_only_all = false;
  absl::flat_hash_set<std::string> wrap_targets;  // every name a `wrap` of this walk writes
  [[nodiscard]] bool holds_only_bits(std::string_view base) const {
    return bits_only_all || bits_only_typed.contains(base) || bits_only_typed.contains(Bundle::get_first_level(base));
  }
  // A write joined a name to one of the two sets above after reads may have
  // used its declared range (a register is read before it is written): what the
  // walk derived so far is wrong. The runner restarts it with the name known.
  bool declared_range_retracted = false;
  // Tuple-parameter fields of the inlined calls (`inl1_p.index`): bound once,
  // so all upass.bitwidth knows of one is its declared type.
  absl::flat_hash_set<std::string> param_fields;
  // Values (upass.bitwidth) whose range is unbounded because they are integers
  // too WIDE for an i64 range (`x << n`, a u40 product, a u64): unlike a value
  // nothing derived a range for, these may not fit any narrower typed
  // destination or parameter. The runner adds a read of an opaque Sub output
  // (opaque_sub_outputs), which is judged the same way. Transient; cleared
  // with the stash.
  absl::flat_hash_set<std::string> wide_values;
  // Test-block INSTANCE HANDLES (`mut d = dut`, bare dotted access sugar for
  // an anonymous regref): handle name -> the unit it drives. A handle is not a
  // tuple: its fields are the unit's ports (and, through the sim, its state), so
  // a poke `d.en = v` is checked against the input's kind and never creates a
  // field, and a read `d.o` is a runtime value with the port's declared facts.
  // The runner binds them; constprop reads through them. Transient; cleared
  // with the stash.
  absl::flat_hash_map<std::string, std::shared_ptr<Lnast>> instance_handles;

  // The range of instance output `path` ("handle.port"); nullptr when unknown.
  const Port_range* sub_output_range(std::string_view path) const {
    const auto dot = path.find('.');
    if (dot == std::string_view::npos) {
      return nullptr;
    }
    const auto h = sub_output_ranges.find(path.substr(0, dot));
    if (h == sub_output_ranges.end()) {
      return nullptr;
    }
    const auto f = h->second.find(path.substr(dot + 1));
    return f == h->second.end() ? nullptr : &f->second;
  }

  // Names whose nil initializer was SYNTHESIZED by the runner's
  // inliner (output seeds, untyped-param prologues). The typecheck rule
  // "an unset/nil scalar destination does not infer a tuple shape from a
  // tuple RHS" exempts these — the prologue legally binds a tuple over its
  // own nil seed. Transient; cleared with the other per-run state.
  absl::flat_hash_set<std::string> nil_seeded;

  // A subset of nil_seeded: the RAW, never-yet-written scalar integer/bool
  // output seed (the inliner's `res = nil` before the body runs). Reading such
  // a name in an arithmetic/shift op is a read-before-write — a compile error
  // (the result of an op with nil is illegal), unlike a runtime-DRIVEN nil
  // placeholder (which stays nil_seeded and folds structurally). The first real
  // store to the name clears it (constprop process_store); only the
  // never-written case survives to be rejected by report_nil_operand. Transient.
  absl::flat_hash_set<std::string> uninitialized;

  // The strict comptime-fold read (ex runner_fold_fn / fold_ref):
  // a concrete (no-unknowns) value on a TRIVIAL-SCALAR binding. A
  // multi-entry tuple or named 1-tuple never inlines (position-0 truncation),
  // and unknown-carrying values never inline (LEC-breaking). A var modified
  // under an uncertain if-arm is invalidated on scope-exit (leave_scope sets
  // its trivial invalid), so it is not a known-const here and never folds —
  // it is runtime-divergent, NOT nil.
  std::optional<Dlop> known_const_scalar(std::string_view name) const {
    // ONE scope walk (was is_known_const + get_bundle + get_trivial: three). Same answer: the trivial value must
    // be valid and fully known, and the bundle it lives in a trivial scalar.
    if (name.empty()) {
      return std::nullopt;
    }
    const auto [var, field] = get_var_field(name);
    const auto* slot = find_slot_read(var);
    if (slot == nullptr) {
      return std::nullopt;
    }
    const auto path = bundle_path::of_string(field);
    if (!(*slot)->has_trivial(path)) {
      return std::nullopt;
    }
    const Dlop& v = (*slot)->get_trivial(path);
    if (v.is_invalid() || v.has_unknowns()) {
      return std::nullopt;
    }
    if (var == name) {
      if (!(*slot)->is_trivial_scalar()) {
        return std::nullopt;
      }
    } else if (auto sub = (*slot)->get_bundle(path); sub && !sub->is_trivial_scalar()) {
      return std::nullopt;
    }
    return v;
  }

  // The COMPTIME read: same trivial-scalar binding as known_const_scalar, but
  // unknown-carrying values (`0sb?`) come through. Any bound Dlop IS a
  // compile-time value — `0ub????` is as elaborated as `0xA`. The two readers
  // differ only in what they are FOR: known_const_scalar feeds hardware
  // inlining, where substituting x-bits is LEC-breaking; this one feeds
  // comptime-only consumers (cputs) that merely render the value as text.
  std::optional<Dlop> comptime_scalar(std::string_view name) const {
    if (name.empty()) {
      return std::nullopt;
    }
    const auto [var, field] = get_var_field(name);  // one scope walk (was has_trivial + get_bundle + get_trivial)
    const auto* slot = find_slot_read(var);
    if (slot == nullptr) {
      return std::nullopt;
    }
    const auto path = bundle_path::of_string(field);
    if (!(*slot)->has_trivial(path)) {
      return std::nullopt;
    }
    if (var == name) {
      if (!(*slot)->is_trivial_scalar()) {
        return std::nullopt;
      }
    } else if (auto sub = (*slot)->get_bundle(path); sub && !sub->is_trivial_scalar()) {
      return std::nullopt;
    }
    if (const auto& v = (*slot)->get_trivial(path); !v.is_invalid()) {
      return v;
    }
    return std::nullopt;
  }

  // Runtime tuple-slot refs (loop-migration Step 1): dst tuple →
  // slot → source ref name, for slots whose value is runtime (the bundle
  // stores null there). The runner rewrites `t[slot]` / `for x in t` into a
  // copy from the ref. Erased wholesale when the dst tuple is rebuilt.
  absl::flat_hash_map<std::string, std::map<std::string, std::string>> tuple_slot_ref;

  // The SOURCE variable of each positional slot of a tuple literal that was a
  // bare variable (`(b, a)`): dst tuple -> positional slot -> source name. A
  // typed-tuple construction binds such a slot to the field it spells (naming
  // exception 2, 06-functions.md), a fact the folded bundle no longer carries.
  // Erased wholesale when the dst tuple is rebuilt.
  absl::flat_hash_map<std::string, std::map<std::string, std::string>> tuple_slot_src;

  // Field paths explicitly READ or WRITTEN this run, keyed per unit
  // ("<unit>\t<var>.<field>"). Detupled wire/reg leaves ride plain dotted refs
  // (never tuple_get), and a runtime store leaves no comptime value behind —
  // so constprop's unset-unused-field warning cannot infer set/used from the
  // bundle entries alone. The runner records every dotted ref OPERAND here
  // (resolve_node_operands); constprop records every non-nil dotted STORE
  // (record_field_write) and tuple_get read. Suppression-only: a stale or
  // spurious key can only hide a warning, never invent one. Transient;
  // cleared with the other per-run state.
  absl::flat_hash_set<std::string> field_touched;

  // Key builder for field_touched: unit-scoped (io.* paths recur across
  // units) with any ___ssa_N suffix stripped from the base segment so
  // insert (may see an SSA-renamed base) and lookup (varmap base name) agree.
  static std::string field_touch_key(std::string_view unit, std::string_view path) {
    std::string_view base = path;
    std::string_view rest;
    if (const auto dot = path.find('.'); dot != std::string_view::npos) {
      base = path.substr(0, dot);
      rest = path.substr(dot);
    }
    if (const auto pos = base.find("___ssa_"); pos != std::string_view::npos) {
      base = base.substr(0, pos);
    }
    std::string key;
    key.reserve(unit.size() + 1 + base.size() + rest.size());
    key += unit;
    key += '\t';
    key += base;
    key += rest;
    return key;
  }

  bool set(std::string_view key, std::shared_ptr<Bundle> bundle);
  bool set(std::string_view key, const Dlop& trivial);
  bool set(std::string_view key, const spool_ptr<Dlop>& trivial) { return set(key, *trivial); }

  bool has_trivial(std::string_view key) const;
  bool has_bundle(std::string_view key) const;
  bool has_known(std::string_view key) const { return has_trivial(key) || has_bundle(key); }

  /// Returns true iff `name` holds a concrete Dlop with no unknown bits.
  bool is_known_const(std::string_view name) const;

  // Dlop can be 0sb? or 123 or string or bool or nil or runtime (0sb? and runtime?)
  const Dlop& get_trivial(std::string_view key) const;
  std::shared_ptr<Bundle> get_bundle(std::string_view key) const;
  // COW variant for in-place mutation: un-shares the varmap slot before
  // returning it, so writes don't leak into whole-bundle-assignment aliases
  // (`p2 = p1` stores the same pointer). Bare variable names only.
  std::shared_ptr<Bundle> get_bundle_for_write(std::string_view var);

  // Read-only companion to get_bundle_for_write: same write-scope search
  // (find_decl_scope, stops at the Function barrier) but NEVER unshares /
  // clones. Returns a borrowed pointer to the live slot bundle, or nullptr
  // when `var` has no live declaring scope. For probing a binding before
  // deciding whether to take the (cloning) write path. Bare variable names.
  const Bundle* peek_writable_bundle(std::string_view var) const;

  void dump() const;

private:
  // Owns every scope ever created. deque keeps emplaced pointers stable so
  // `stack` and `block_scope_index` can hold raw pointers safely.
  std::deque<Scope> scope_storage;

  // Stable mapping from caller-supplied scope key (LNAST nid hash) to the
  // Scope object that represents that block. Re-pushing the same key on a
  // later iteration recovers the same Scope.
  absl::flat_hash_map<uint64_t, Scope*> block_scope_index;

  // Name -> the active scopes whose varmap holds it, in stack order (innermost
  // last), kept in step with every varmap insert and every scope push/pop; and
  // the stack depths of the active Function scopes and uncertain-arm scopes.
  // Every lookup used to walk the scope chain (O(depth) per access, cubic on a
  // deep if nest); with this the innermost declaring scope is the back of the
  // name's list, checked against the innermost Function barrier.
  absl::flat_hash_map<std::string, absl::InlinedVector<Scope*, 2>> bindings_;
  std::vector<int> func_depth_;
  std::vector<int> uncertain_depth_;
  void bind(Scope* s, std::string_view var);
  void push_scope(Scope* s);
  void pop_scope();
  [[nodiscard]] Scope* anchor(std::string_view var);

  // Walks the active stack from innermost outward, stopping at and including
  // the nearest Function scope. This is the WRITE/anchor variant —
  // a callee body cannot mutate caller variables. Reads use
  // find_decl_scope_read, which crosses the Function barrier (closure
  // capture of outer comptime consts).
  Scope* find_decl_scope(std::string_view var);
  const Scope* find_decl_scope(std::string_view var) const;
  // An uncertain scope lies between the innermost scope and `decl` (exclusive).
  bool crosses_uncertain_scope(const Scope* decl) const;
  const Scope* find_decl_scope_read(std::string_view var) const;
  // The same read-transparent walk, returning the varmap slot itself: the caller that needs the bundle
  // (has_trivial, get_trivial, get_bundle, ...) would otherwise hash `var` once to find the scope and a
  // second time to fetch the slot. nullptr: not declared.
  const std::shared_ptr<Bundle>* find_slot_read(std::string_view var) const;

public:
  // True when `var` is visible only ACROSS a Function barrier:
  // readable (closure capture) but not writable. A write to such a name is
  // a compile error at the caller (the runner/passes report it).

private:
  // If any active scope was marked uncertain via mark_current_uncertain,
  // record `name` on the innermost such scope so leave_scope can invalidate
  // it once the arm exits. Compiler temps (`%N`) are recorded too — an
  // if-expression result tmp written under an uncertain arm is conditionally
  // divergent and must be invalidated like a named var (see the .cpp comment).
  void record_uncertain_modification(std::string_view name);

  static std::pair<std::string_view, std::string_view> get_var_field(std::string_view key) {
    // Single quote-aware scan (was two: get_first_level + get_all_but_first_level
    // each re-ran find_top_dot). Byte-identical: npos -> {key,"0"}; else split at
    // the top dot, empty tail -> "0".
    const auto dot = bundle_key::find_top_dot(key);
    if (dot == std::string_view::npos) {
      return std::make_pair(key, std::string_view("0"));
    }
    auto field = key.substr(dot + 1);
    return std::make_pair(key.substr(0, dot), field.empty() ? std::string_view("0") : field);
  }
};
