// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <print>
#include <stack>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "diag.hpp"
#include "hhds/attrs/name.hpp"
#include "hhds/attrs/srcid.hpp"
#include "hhds/source_locator.hpp"
#include "hhds/tree.hpp"
#include "hlop/dlop.hpp"
#include "lnast_attrs.hpp"
#include "lnast_ntype.hpp"

// Shared positional schema for Lnast_ntype::rolled_for. Every producer and
// consumer uses these names instead of duplicating magic child indices.
namespace lnast_rolled_for {
enum Child : std::size_t {
  index = 0,
  first,
  step,
  count,
  activation,
  next_active,
  carries,
  source_body,
  lowering_payload,
  arity,
};
}  // namespace lnast_rolled_for

// Local replacements for the legacy `(level, pos)` accessors. `level_of`
// walks the parent chain, so it's diagnostic-only — algorithmic users
// (pass/locator) carry depth along their pre-order walk instead.
inline int32_t level_of(const hhds::Tree::Node_class& nid) {
  int32_t d = 0;
  auto p = nid.parent();
  while (p.is_valid()) {
    ++d;
    p = p.parent();
  }
  return d;
}
inline int64_t pos_of(const hhds::Tree::Node_class& nid) { return nid.get_class_index().value; }

using Lnast_nid = hhds::Tree::Node_class;

// Detached leaf payload. Structural nodes are just Lnast_ntype values and
// should be inserted with Lnast::add_child(parent, type). A detached
// Lnast_node is only needed when code must carry a ref/const result before it
// knows where that leaf will be inserted.
class Lnast_node {
public:
  enum class Kind : uint8_t { invalid, ref, constant };

  Lnast_node() = default;

  static Lnast_node create_invalid() { return Lnast_node(); }
  static Lnast_node create_ref(std::string_view name) { return Lnast_node(Kind::ref, std::string{name}); }
  static Lnast_node create_const(std::string_view value) { return Lnast_node(Kind::constant, std::string{value}); }
  static Lnast_node create_const(int64_t v) { return Lnast_node(Kind::constant, std::to_string(v)); }

  bool is_invalid() const { return kind == Kind::invalid; }
  bool is_ref() const { return kind == Kind::ref; }
  bool is_const() const { return kind == Kind::constant; }

  Lnast_ntype::Lnast_ntype_int get_type() const {
    switch (kind) {
      case Kind::invalid : return Lnast_ntype::create_invalid();
      case Kind::ref     : return Lnast_ntype::create_ref();
      case Kind::constant: return Lnast_ntype::create_const();
    }
    return Lnast_ntype::create_invalid();
  }

  std::string_view get_name() const { return text; }
  void dump() const;

private:
  Lnast_node(Kind k, std::string value) : kind(k), text(std::move(value)) {}

  Kind kind{Kind::invalid};
  std::string text;
};

// ── Per-Lnast name interner ─────────────────────────────────────────────────
// Maps node-name strings to a signed int32 id and back. One pool per Lnast (the
// single-writer unit — no locks, mirrors hhds::Source_locator's ownership). The
// id is a SIGNED index into `strings_`: 0 = empty, +idx = an ordinary name,
// -idx = a `%`-prefixed SSA temp. Both signs resolve to the SAME pooled string
// (resolve = strings_[abs(id)]); the sign only classifies tmp-ness, so
// Lnast::is_tmp collapses to `id < 0` (no per-char prefix scan). intern() dedups
// BOTH families — the same string always yields the same id, which is what lets
// passes compare/key on the int instead of the text (a renamed tmp set on a def
// and its uses must share one id). The id is in-memory only: export_into writes
// resolved strings to hhds::attrs::name and adopt re-interns them.
class Lnast_name_pool {
public:
  Lnast_name_pool() { strings_.emplace_back(); }  // index 0 = empty sentinel ("")

  // Dedup-intern `s`. Empty → 0. A leading '%' (parser-impossible, the SSA
  // temp marker) → negative id; any other name → positive id.
  int32_t intern(std::string_view s) {
    if (s.empty()) {
      return 0;
    }
    if (const auto it = map_.find(s); it != map_.end()) {
      return it->second;
    }
    const auto idx = static_cast<int32_t>(strings_.size());
    strings_.emplace_back(s);  // deque: addresses stable, so the view key below never dangles
    const int32_t id = (s.front() == '%') ? -idx : idx;
    map_.emplace(std::string_view{strings_.back()}, id);
    return id;
  }

  // Stable string for an id (valid for the Lnast's lifetime — the pool only
  // grows, entries are never erased). 0 / out-of-range → empty.
  [[nodiscard]] std::string_view resolve(int32_t id) const {
    const auto idx = static_cast<size_t>(id < 0 ? -id : id);
    return idx != 0 && idx < strings_.size() ? std::string_view{strings_[idx]} : std::string_view{};
  }

private:
  std::deque<std::string> strings_;                     // index 0 = ""; element addresses stable (deque)
  absl::flat_hash_map<std::string_view, int32_t> map_;  // keys view into strings_ (one copy per unique name)
};

// ── Bitwidth metadata side-channel (populated by upass/bitwidth) ─────────────
// A lightweight POD mirror of Lnast_range stored on the Lnast after the
// bitwidth pass runs.  lnast_range.hpp is intentionally NOT included here to
// avoid a dependency between lnast/ and upass/bitwidth/.
struct BitwidthEntry {
  int64_t min{0};
  int64_t max{0};
  bool unbounded{true};  // no derivable [min,max] (no +inf/-inf)

  bool is_unbounded() const noexcept { return unbounded; }
  bool is_constant() const noexcept { return !unbounded && min == max; }
};

struct Lnast_bitwidth_meta {
  absl::flat_hash_map<std::string, BitwidthEntry> ranges;  // keyed by signal name (case-sensitive)
  bool empty() const noexcept { return ranges.empty(); }
};

// ── I/O metadata side-channel (populated by upass/ssa when ssa:1 is set) ────
// Separate from hhds::TreeIO (which is tree-replacement plumbing).
// Scalar type kind of an I/O leaf, used for call-site argument disambiguation
// (06-functions.md §"Argument naming"): a positional actual may bind to a
// parameter when their kinds make the mapping unique. `none` = untyped (the
// param must then be named unless it is the only argument).
enum class Io_kind : uint8_t { none, integer, boolean, string };
// The signal class of a `Clock`/`Reset`-typed input (docs 07-typesystem "Clock
// and Reset"): clocks and resets bind BY TYPE, never by name. Such a port is a
// 1-bit Io_kind::boolean (a `Reset` is Bool-like; a `Clock` is a 1-bit signal
// that only drives clock pins), so every width/kind path treats it as a `Bool`
// port and only the binding rules (implicit clock/reset, call-site auto-wire)
// read `sig`.
// `Clear` is Bool-like and binds by type like a Reset; appended so
// the persisted values (compile cache, ln: manifest) keep their meaning.
enum class Io_sig : uint8_t { none, clock, reset, clear };

struct Lnast_io_entry {
  std::string name = {};  // field name, no $ / % prefix
  int32_t bits = 0;       // 0 = unknown / infer from context
  bool is_signed = true;
  bool is_ref = false;  // input declared with `ref` → write-back on inline
  // Input declared with `...` (var-args, `comb foo(...rest)`). The
  // marker rides the io store's default-value slot as `const "..."` (mirroring
  // the `ref` sentinel) and is harvested here by the SSA upass. A var-arg
  // param gathers every actual not consumed by a fixed leading param into one
  // synthesized tuple at the call site (the comb inliner) and flags the lambda
  // as a not-fully-typed template (func_extract).
  bool is_varargs = false;
  Io_kind kind = Io_kind::none;  // scalar kind from the param's prim_type
  // Pipe stages annotation (outputs of a `pipe` func_def only).
  // From the trailing `stages(min,max)` io node: min 0 = absent (comb/mod),
  // max 0 with min>0 = unconstrained (bare `pipe`). The LN pipe upass keys
  // its output-flop insertion off these; the declared range rides verbatim
  // (LG pass1 narrows by sigma later, never here).
  int32_t stages_min = 0;
  int32_t stages_max = 0;
  // Declared NAMED type of the param (`self:t1` → "t1"); empty when
  // untyped or annotated with a primitive type. The inliner's typed-self
  // `does`-check keys off inputs[0].type_name.
  std::string type_name = {};
  // Declared `int(min,max)` range when the param's type pins explicit bounds
  // (`a:int(min=0,max=99)`). Drives overload dispatch: the candidate whose range
  // CONTAINS the argument is selected (a `does`-style range containment), which a
  // power-of-two `bits` window cannot express. has_range=false → use `bits`.
  bool has_range = false;
  int64_t range_min = 0;
  int64_t range_max = 0;
  // The same exact bounds when they do NOT fit an i64 (a 62+-bit unsigned or
  // 63+-bit signed port), where has_range stays false and `bits` alone is only
  // the power-of-two window: `unsigned(max=10**20)` must not read back as its
  // 67-bit window's max. Both set or neither. Recomputed by every upass_ssa run;
  // the compile cache and the ln: manifest persist it for a restored unit.
  std::optional<Dlop> wide_range_min = {};
  std::optional<Dlop> wide_range_max = {};
  // Input declared with a DEFAULT value (`comb f(in1:u4, in2=3)`).
  // The default expression is lowered as a body-prologue store into the
  // default_value_name() local, never into the port itself (self-contained, so
  // it survives func_extract and evaluates in param-tuple scope). The port is
  // what the body reads: the unit's own module drives it from its input, and
  // only the comb inliner, at a call that OMITS the arg, binds the port from
  // that local. This flag (from the io store's `__default` sentinel slot) lets
  // the inliner (a) not error when the arg is omitted and (b) skip the
  // prologue store when the arg IS provided. Comb-only.
  bool has_default = false;
  [[nodiscard]] static std::string default_value_name(std::string_view param) { return std::format("__default_{}", param); }
  // The input whose default_value_name() `local` is (empty when it is not one).
  [[nodiscard]] static std::string_view default_value_param(std::string_view local) {
    constexpr std::string_view prefix = "__default_";
    return local.starts_with(prefix) ? local.substr(prefix.size()) : std::string_view{};
  }
  // Array-typed port (`a:[N]T`): the port is the PACKED bus of N lanes
  // (`bits` = N*elem_bits, unsigned); lnast.tolg registers an element view for
  // it so `a[i]` reads/writes lower like a body `mut` array. 0 = not an array.
  int64_t array_size = 0;
  int32_t elem_bits = 0;
  bool elem_signed = false;
  bool elem_bool = false;  // retain Bool versus U1 across packed array ports
  // The dimensions below the outer one of a MULTI-dimensional array port
  // (`r:[2][4]u8`: array_size 2, inner_dims {4}, elem_bits 32 = one packed
  // row), outermost first; empty for a one-dimensional port. The leaf element
  // is elem_bits / product(inner_dims) bits wide and elem_signed.
  std::vector<int64_t> inner_dims = {};
  // An integer port bound prp2lnast could not fold
  // (`a:unsigned(bits=N * 4)` on a GENERIC lambda): the RAW TEXT of each
  // prim_type_int bound leaf (a `%tmp` ref defined by the body prologue, a
  // generic name, or a literal such as `0`/`nil`), set only when at least one
  // side is a ref. `bits`/`has_range` stay 0/false (never a silent 1-bit port);
  // the specializer folds these once the generics are bound.
  std::string bound_max_text = {};
  std::string bound_min_text = {};
  [[nodiscard]] bool has_deferred_bound() const noexcept { return !bound_max_text.empty() || !bound_min_text.empty(); }
  // `Clock`/`Reset`-typed port (kind stays boolean, see Io_sig).
  Io_sig sig = Io_sig::none;
  [[nodiscard]] bool is_clock() const noexcept { return sig == Io_sig::clock; }
  [[nodiscard]] bool is_reset() const noexcept { return sig == Io_sig::reset; }
  [[nodiscard]] bool is_clear() const noexcept { return sig == Io_sig::clear; }
  // Release pair (`q:U4:[drive=q_oe]`): the port of the same direction and width whose bit i is 0 where bit i of this
  // port is released (high impedance); the value bit is `?` there. Empty = the port always drives.
  std::string drive = {};
  // `p:U1:[drive=p_oe, pad=p_in]`, outputs only: the input port that reads the same bidirectional pin.
  std::string pad = {};
};
struct Lnast_tree_io {
  std::vector<Lnast_io_entry> inputs;
  std::vector<Lnast_io_entry> outputs;

  // Declaration queries are frequent in the runner. Keep the ordered vectors
  // as the signature contract, but index names lazily instead of scanning all
  // ports for each lookup. Encoded indices avoid pointers invalidated by vector
  // growth; callers that mutate either vector invalidate the cache explicitly.
  mutable absl::flat_hash_map<std::string, size_t> name_index_;
  mutable bool name_index_valid_ = false;

  [[nodiscard]] const Lnast_io_entry* find(std::string_view name) const {
    if (!name_index_valid_) {
      name_index_.clear();
      name_index_.reserve(inputs.size() + outputs.size());
      for (size_t i = 0; i < inputs.size(); ++i) {
        name_index_.try_emplace(inputs[i].name, i);
      }
      for (size_t i = 0; i < outputs.size(); ++i) {
        name_index_.try_emplace(outputs[i].name, inputs.size() + i);
      }
      name_index_valid_ = true;
    }
    auto it = name_index_.find(name);
    if (it == name_index_.end()) {
      // A port named by a backticked type word keeps its quotes in LNAST
      // (`` `U8` `` is a name, `U8` the type) while the GraphIO port and
      // every canonicalized lookup spell it bare: both spellings name it.
      if (name.size() >= 2 && name.front() == '`' && name.back() == '`') {
        it = name_index_.find(name.substr(1, name.size() - 2));
      } else if (!name.empty()) {
        it = name_index_.find(absl::StrCat("`", name, "`"));
      }
      if (it == name_index_.end()) {
        return nullptr;
      }
    }
    if (it->second < inputs.size()) {
      return &inputs[it->second];
    }
    return &outputs[it->second - inputs.size()];
  }

  void invalidate_index() noexcept {
    name_index_valid_ = false;
    name_index_.clear();
  }

  bool empty() const noexcept { return inputs.empty() && outputs.empty(); }
};

// One `pub` export of a file unit (the LiveHD docs).
// kind: "value" (comptime/const declaration) | "comb" | "mod" | "pipe" |
// "fluid" (exported definition; its tree url is `<unit>.<name>`).
// srcid: the pub declaration's SourceId in the unit's locator —
// the kernel-synthesized `<unit>.__pub` wrapper anchors its nodes here.
// 0 when unknown (e.g. a manifest-restored pub list).
struct Lnast_pub_entry {
  std::string name;
  std::string kind;
  hhds::SourceId srcid = 0;
  // Explicit lgraph/module-name override (`pub comb f::[lg="name"]`). Empty
  // when unset (the artifact keeps the mangled `<file>.<entity>` name). The
  // `lg` attribute is pub-only, so this rides the pub entry; func_extract copies
  // it onto the extracted Lnast's lg_name_. Default
  // member initializer so existing `{name, kind}` / `{name, kind, srcid}`
  // aggregate initializers stay valid (no -Wmissing-field-initializers).
  std::string lg = {};
};

class Lnast {
private:
  // Memo for upass.tolg's pure per-tree scans (see tolg_scan_cache()).
  struct Tolg_scan_cache {
    std::optional<bool> declares_reg;
    std::optional<bool> declares_reset_reg;
    std::optional<bool> needs_clock;
    std::optional<bool> needs_reset;
    std::optional<bool> activation_capable;
    std::optional<bool> asserts;
    bool holds_checks = false;
    // Clear: the leaf scan (state a clear restores), the
    // transitive need (this unit or a mod/pipe it reaches holds such state),
    // and the registry result (a `clear` input is minted here).
    std::optional<bool> declares_clearable;
    std::optional<bool> clear_down;
    std::optional<bool> needs_clear;
    std::optional<std::vector<std::string>> callee_names;
    // The callee names of the calls that bind `clear=` by name, and of those
    // that do not (one entry per call), filled with callee_names.
    std::optional<std::vector<std::string>> clear_bound_callees;
    std::optional<std::vector<std::string>> clear_omitted_callees;
    // The unit's local valid-port facts (upass_tolg
    // valid_port_facts, text form), set by the registry pass and persisted by
    // the compile cache: a restored metadata-only tree cannot rescan its body.
    std::optional<std::string> valid_summary;
    // The unit's solved hidden valid ports (valid_ports_text), set
    // by the registry pass and persisted with the lowered metadata: a restored
    // body was built with them, and the compile cache compares them.
    std::optional<std::string> valid_ports;
  };
  mutable Tolg_scan_cache tolg_scan_cache_;

  // Forest must outlive the tree — HHDS Tree::forest_ptr is a raw pointer
  // and TreeIO::forest_owner_ is weak, so dropping our shared_ptr would
  // leave forest_ptr dangling.
  std::shared_ptr<hhds::Forest> forest_;
  std::shared_ptr<hhds::TreeIO> treeio_;
  std::shared_ptr<hhds::Tree> tree_;
  std::string top_module_name;
  Lnast_nid undefined_var_nid;
  // Durable lambda kind ("comb" / "pipe" / "mod" / ...; empty =
  // file-level / unknown). Stamped by func_extract when a lambda is
  // extracted into its own tree. Consumers gate on THIS, never on
  // stages_min>0 — a mod output legitimately stamps stages(0,0) or
  // stages(nil,nil) and a mod tree must not be mistaken for a pipe.
  std::string lambda_kind_;
  std::optional<std::string> test_name_;
  bool verilog_origin_ = false;  // read by inou.slang (see is_verilog_origin)
  // Transient handoff from uPass_ssa to the shared runner. The source body is
  // structurally reusable, but it contains straight-line scalar redefinitions
  // whose output names must be versioned while streaming. This is deliberately
  // not serialized: restored compile-cache LNASTs are already post-upass.
  bool stream_ssa_ = false;
  // Names selected by uPass_ssa's conservative straight-line scan. This is
  // transient runner state (like stream_ssa_): serialized LNASTs already
  // contain the emitted SSA names and must not stream-version again.
  absl::flat_hash_set<std::string> stream_ssa_names_;
  // `<base>__w<N>` names upass::demote_stale_ssa minted in THIS tree for a
  // private SSA version of `<base>`, mapped to `<base>`. A source-authored
  // `x__w2` is never in it, so the runner can recover a demoted version's
  // source name (argument-naming exception 2) without mistaking a user
  // identifier for one, and upass.tolg can see that `w__w1` is a version of
  // array `w`. It names nodes of the post-upass body, so the compile cache and
  // the ln: manifest persist it with that body.
  absl::flat_hash_map<std::string, std::string> ssa_demoted_;
  // A bare register argument still spells its source name after program
  // ordering redirects the read. Keep this separate from SSA aliases:
  // the register and its companion have distinct storage.
  absl::flat_hash_map<std::string, std::string> register_sources_;
  // Explicit lgraph/module name (`pub comb f::[lg="name"]`). Empty ⇒ the
  // artifact keeps the mangled `<file>.<entity>` (top_module_name). Stamped by
  // func_extract from the file-level pub entry's `lg`. tolg uses this as the
  // GraphIO/graph name (so cgen emits `module <lg>` and `import("lg:<lg>")`
  // resolves) WITHOUT changing top_module_name — the `import("file.entity")`
  // key is unchanged. In-memory only (sibling to lambda_kind_).
  std::string lg_name_;
  // Durable "deferred template" flag. A not-fully-typed lambda — an
  // untyped non-`self` input, a `...args` var-arg param, or an unbound generic
  // `<T>` — is kept as LNAST but emits NO LGraph at definition time; the
  // concrete form is produced per call site (`comb` inlines, `pipe`/`mod`/
  // `fluid` specialize into a Sub). Stamped by func_extract when the extracted
  // signature is not fully typed; cleared on a specialized clone. tolg + the
  // no-LGraph gate read it. In-memory only (sibling to lambda_kind_).
  bool template_ = false;
  bool blackbox_ = false;
  // Pre-elaborated import: a unit LOADED from an `ln:` directory as an import
  // (its io_meta/bw_meta were restored from the manifest, its body is already
  // the post-upass form). pass.upass SKIPS re-elaborating it (no SSA / runner /
  // bitwidth re-walk — that would both waste time and re-version its private
  // `___ssa_` names) but still registers it for call resolution and lowers it
  // via tolg. In-memory only; set by the kernel ln: import loader.
  bool pre_elaborated_ = false;
  // Converged in an earlier round of the kernel's import_defer iterate loop:
  // this unit's walk completed with every import resolved, so its body is
  // already the final post-upass form. A later round (run because some OTHER
  // unit was still blocked) must not re-walk it — re-running SSA re-versions
  // its private `___ssa_` names into the `__wN` namespace prp_writer already
  // uses in generated sources, and uPass_pipe would double its output flop.
  // Unlike pre_elaborated_ the body stays visible to the inliner/registry (a
  // unit blocked this round may still need to inline a converged `comb`).
  // In-memory only; set by the kernel iterate loop, never serialized.
  bool upass_converged_ = false;
  // Compile-cache restore marker. This is deliberately distinct from
  // upass_converged_: import-defer also marks successfully elaborated units
  // converged, but those units still need their first tolg lowering. Cached
  // units already have their final graph in the library and skip tolg.
  bool graph_restored_ = false;
  // The trees whose call sites minted this runner-spawned specialization
  // (pass.upass records every minter, a deduplicated re-mint included); empty
  // for every other tree. The compile cache keeps a restored specialization
  // only while a restored minter still calls it. In-memory only.
  std::vector<std::string> minters_;
  // `::[timecheck=false]` on this lambda (func_extract / a streamed lambda),
  // or a tree inou.slang produced: the TIMING checks are off (see
  // is_timecheck_off). Persisted by the compile cache and the ln: manifest.
  bool skip_timecheck_ = false;
  // `::[validcheck=false]` on this lambda: no
  // invalid-read check (compile time or simulation) at its commit points. A
  // Verilog-origin unit never gets the check either (see is_validcheck_off).
  // Persisted by the compile cache and the ln: manifest.
  bool skip_validcheck_ = false;
  // This unit is a `fluid` lambda. prp2lnast desugars its body into
  // ordinary statements plus the handshake attributes (`x.[valid]`,
  // `x.[retry]`); it lowers like a `mod` (lambda kind "mod") whose GraphIO
  // tolg extends with one `<port>_valid`/`<port>_retry` pair per top-level data
  // port (never in io_meta, so call arity and result shape are unchanged).
  // Persisted by the compile cache and the ln: manifest.
  bool fluid_ = false;
  // `::[fluidcheck=false]` on a fluid lambda, a raw
  // fluid block. Its ports stay fluid (tolg mints the handshake as for any
  // fluid unit) but its body follows the `mod` rules: prp2lnast infers
  // nothing, tolg lets it instantiate a `mod` or a `pipe`, and the
  // invalid-read check applies as in a `mod`. Persisted by the compile cache
  // and the ln: manifest.
  bool skip_fluidcheck_ = false;
  // DCE mark-only mode: dead statement class-indices for the CURRENT body
  // (see is_dce_dead above). In-memory only — lg-only flows drop the LNAST
  // after tolg, and any body swap invalidates the ids.
  absl::flat_hash_set<int64_t> dce_dead_stmts_;
  // See set_lowering_body / Lowering_scope.
  std::shared_ptr<hhds::Tree> lowering_tree_;
  absl::flat_hash_set<int64_t> lowering_dead_stmts_;
  // Blackbox (unknown-definition) modules this unit instantiates — stamped by
  // inou.slang when slang elaborates with --ignore-unknown-modules. The pyrope
  // re-emission imports these exactly like emitted submodules (the definition
  // is supplied externally at recompile time). In-memory only (sibling to
  // lambda_kind_).
  std::vector<std::string> external_modules_;
  std::vector<std::string> imported_packages_;                         // `pkg.PARAM` provenance imports
  bool is_package_unit_ = false;                                       // pub-comptime-const namespace unit
  absl::flat_hash_map<std::string, std::string> package_const_exprs_;  // const name → defining-expr pyrope text
  absl::flat_hash_map<std::string, std::string> package_const_types_;  // const name → type text (U5/S10)
  absl::flat_hash_map<std::string, std::string> io_type_names_;        // port name → imported alias text
  // Generic type parameters (`<T, U>`) recorded by func_extract from
  // the func_def generics child (a seam: the per-`T` body substitution lands
  // in a follow-up goal; this only preserves the names so a template carrying
  // generics is detected and its mangling reserved).
  std::vector<std::string> generics_;
  // Declaration DEFAULT for each generic (`<T, N=1>`), aligned with
  // generics_ (empty string = no default). The stored text is the default's
  // source form (a type `u8`, a constant `1`, or a lambda name `inc`) — the
  // runner re-classifies it exactly like an explicit `<…>` argument when the
  // generic is left unbound at a call site.
  std::vector<std::string> generic_defaults_;
  // The file's `pub` export list, recorded by prp2lnast on the
  // file-level (top) Lnast. kind is "value" for `pub const`/`pub comptime`
  // declarations or the lambda kind ("comb"/"mod"/"pipe"/"fluid") for
  // exported definitions. In-memory only (like lambda_kind_): the durable
  // forms are the `<unit>.__pub` wrapper tree and the manifest pub index.
  std::vector<Lnast_pub_entry> pub_list_;
  // Pyrope's parser emits named comb/pipe/mod bodies directly as sibling
  // `top -> [io, stmts]` trees. They travel with their source-unit wrapper
  // until pass.upass takes ownership. The raw compile cache serializes this
  // sidecar forest recursively because a mixed restored+fresh rebuild still
  // needs every clean function body; post-upass artifacts remain ordinary
  // independent units.
  std::vector<std::shared_ptr<Lnast>> streamed_lambda_lnasts_;
  // Folded comptime leaves of the pub VALUE exports, stamped by
  // uPass_constprop when the file-scope walk completes: (flat dotted path,
  // pyrope const text) pairs — a scalar contributes ("name", "12"), a bundle
  // one pair per data leaf ("cfg.gain", "2"). The kernel synthesizes the
  // `<unit>.__pub` wrapper from this (the materialized tree can't be used:
  // a fully-folded scalar const store is dropped from it).
  std::vector<std::pair<std::string, std::string>> pub_values_;
  // I/O metadata populated by the SSA upass (ssa:1).  Empty unless the SSA
  // pass has run on this LNAST.
  Lnast_tree_io io_meta_;
  // Bitwidth metadata populated by uPass_bitwidth::end_run().  Empty unless
  // the bitwidth pass has run on this LNAST.
  Lnast_bitwidth_meta bw_meta_;
  // Source-provenance table: nodes carry one uint64 SourceId
  // (hhds::attrs::srcid) resolved through this locator. One locator per Lnast
  // (the single-writer unit — no locks); it survives replace_body (the locator
  // belongs to the Lnast, not the tree body). adopt() chains it to the loaded
  // Forest's source_map as a read-only base; export_into unions it back.
  hhds::Source_locator srcloc_;
  // While nonzero, set_data stamps every def-bearing node with this id (the
  // enclosing statement's span). Only producers (prp2lnast) drive it; copies
  // and staging rebuilds leave it 0 and carry srcid explicitly.
  hhds::SourceId pending_srcid_{0};
  // Diagnostic-only provenance per inlining site and per lifted carry. Never
  // part of the hardware namespace, structural hash or elaboration decisions.
  absl::flat_hash_map<std::string, std::string> inline_sites_;
  absl::flat_hash_map<std::string, std::string> carry_seeds_;
  // Name interner. Node names ride as an int32 id (attrs::lnast_name) resolved
  // through here. The id is POOL-RELATIVE, and trees/nodes move freely between
  // Lnasts within a compile (staging swaps, cross-unit import resolution,
  // scratch builds, clones) — and get_name resolves via the Lnast OBJECT's pool,
  // not the node's. So every Lnast built during one compile must share ONE pool
  // or `lnastA->get_name(nidB)` (a routine cross-unit read) resolves against the
  // wrong table. The pool is thread-local (active_name_pool()): one per compile
  // (single-threaded), shared by every Lnast on the thread, with no locks; a
  // separate parallel module-compile thread gets its own. Each Lnast still HOLDS
  // its pool by shared_ptr, so a unit built on another thread resolves via its
  // own. In memory only — export_into materializes strings, adopt re-interns.
  std::shared_ptr<Lnast_name_pool> name_pool_{active_name_pool()};

public:
  static constexpr char version[] = "0.1.0";

  explicit Lnast() : Lnast("noname") {}
  explicit Lnast(std::string_view _module_name);
  // Wrap an already-built unattached tree (no Forest, no TreeIO). Used by
  // the upass runner to wrap a `Forest::create_tree_temp` body so the
  // existing add_child / set_data API drives staging emission. The wrapper
  // cannot be replaced (no TreeIO); replace_body() asserts on this Lnast.
  Lnast(std::shared_ptr<hhds::Tree> body, std::string_view _module_name);
  ~Lnast();

  // ── forest interchange (the lhd `ln:` directory = hhds::Forest::save) ───
  // Clone this Lnast's tree (attrs included) into `forest` as a tree named
  // by top_module_name, so N units can ride one Forest::save directory.
  // An explicit storage name permits a template and its default specialization
  // to share a public module name without overwriting either forest body.
  void export_into(hhds::Forest& forest, std::string_view storage_name = {}) const;
  // Wrap one tree of an externally loaded Forest (hhds::Forest::load). The
  // returned Lnast shares ownership of `forest`; replace_body() works (the
  // TreeIO is present). io_meta/bw_meta start empty — re-run the upasses.
  // Returns nullptr when `module_name` is not in the forest.
  static std::shared_ptr<Lnast> adopt(std::shared_ptr<hhds::Forest> forest, std::string_view module_name, std::string_view storage_name = {});

  // ── tree access ─────────────────────────────────────────────────────────
  hhds::Tree& tree() noexcept { return *tree_; }
  const hhds::Tree& tree() const noexcept { return *tree_; }
  std::shared_ptr<hhds::Tree> tree_ptr() const noexcept { return tree_; }
  const std::shared_ptr<hhds::Forest>& forest() const noexcept { return forest_; }

  // Atomically swap the tree body backing this Lnast. `new_body` must be an
  // unattached tree (e.g. from `forest()->create_tree_temp(...)` or
  // `tree_ptr()->clone()`). Slot identity (Tid + name) is preserved; any
  // other holder of this Lnast picks up the new body on next access.
  // Asserts when called on a Lnast constructed without a TreeIO.
  void replace_body(std::shared_ptr<hhds::Tree> new_body);
  // Install `staging`'s body AND adopt its name pool. Node names are interned
  // int32 ids relative to the pool they were built against, so a staging tree
  // built by a pass (prp2lnast / ssa / detuple / func_extract / the upass
  // runner) MUST bring its pool along — swapping only the tree would leave the
  // ids resolving against this Lnast's stale pool. Prefer this over
  // replace_body(staging->tree_ptr()) whenever the new body came from a
  // separately-built Lnast.
  void replace_body(const std::shared_ptr<Lnast>& staging);

  // A comb's private lowering body: its post-walk body after the tree aegraph
  // and DCE (uPass_runner builds it on a copy). The body above stays the
  // source form: it is what callers splice in, what the compile cache stores
  // and what ln:/lnast-dump emit. Only tolg's build of this unit's own graph
  // reads the private one, inside a Lowering_scope. In memory only; every
  // replace_body drops it.
  void share_name_pool_with(const Lnast& other) noexcept { name_pool_ = other.name_pool_; }
  void set_lowering_body(Lnast& lowering);
  [[nodiscard]] bool has_lowering_body() const noexcept { return lowering_tree_ != nullptr; }
  class Lowering_scope {
  public:
    explicit Lowering_scope(Lnast& ln);
    ~Lowering_scope();
    Lowering_scope(const Lowering_scope&) = delete;
    Lowering_scope& operator=(const Lowering_scope&) = delete;

  private:
    Lnast* ln_;
    bool active_ = false;
    std::optional<Tolg_scan_cache> saved_scan_;
  };

  std::string get_simulation_init() const {
    const auto root = get_root();
    if (root.is_invalid()) {
      return {};
    }
    const auto value = root.attr(lnast_attrs::simulation_init);
    return value.has() ? value.get() : std::string{};
  }
  void set_simulation_init(const std::string& program) { get_root().attr(lnast_attrs::simulation_init).set(program); }
  Lnast_nid get_root() const { return tree_->get_root_node(); }

  // ── navigation forwarders (operate on Node_class internally) ────────────
  bool is_root(const Lnast_nid& nid) const { return nid == get_root(); }
  bool is_first_child(const Lnast_nid& nid) const { return nid.is_first_child(); }
  bool is_last_child(const Lnast_nid& nid) const { return nid.is_last_child(); }
  Lnast_nid get_parent(const Lnast_nid& nid) const { return nid.parent(); }
  Lnast_nid get_first_child(const Lnast_nid& nid) const { return nid.first_child(); }
  Lnast_nid get_last_child(const Lnast_nid& nid) const { return nid.last_child(); }
  Lnast_nid get_sibling_next(const Lnast_nid& nid) const { return nid.next_sibling(); }
  Lnast_nid get_sibling_prev(const Lnast_nid& nid) const { return nid.prev_sibling(); }
  Lnast_nid get_child(const Lnast_nid& nid) const { return nid.first_child(); }

  // True iff the node has exactly one child.

  // ── iteration ───────────────────────────────────────────────────────────
  // children(parent): visit each direct child of parent.
  auto children(const Lnast_nid& parent) const { return tree_->sibling_order(parent.first_child()); }
  // depth_preorder(start): walk subtree in pre-order. Yields Node_class.
  auto depth_preorder(const Lnast_nid& start) const { return start.body().nodes(hhds::Tree_order::preorder); }
  auto depth_preorder() const { return tree_->body().nodes(hhds::Tree_order::preorder); }

  // ── io ports ────────────────────────────────────────────────────────────
  // A port is `store(ref name, default, [type], [stages], [attr_set(ref name, const key, const value)]...)`.
  // Its type child, wherever it sits; invalid when the port is untyped.
  [[nodiscard]] Lnast_nid get_port_type(const Lnast_nid& port) const;
  // The value of port attribute `key` (the `drive`/`pad` of Lnast_io_entry); empty when absent.
  [[nodiscard]] std::string_view get_port_attr(const Lnast_nid& port, std::string_view key) const;
  Lnast_nid add_port_attr(const Lnast_nid& port, std::string_view name, std::string_view key, std::string_view value);

  // ── mutation ────────────────────────────────────────────────────────────
  // Structural nodes are inserted with an explicit type. Detached
  // Lnast_node values are only for ref/const/invalid leaves.
  Lnast_nid set_root(Lnast_ntype::Lnast_ntype_int type);
  Lnast_nid add_child(const Lnast_nid& parent, Lnast_ntype::Lnast_ntype_int type);
  Lnast_nid add_child(const Lnast_nid& parent, const Lnast_node& n);

  // ── payload accessors ───────────────────────────────────────────────────
  Lnast_ntype::Lnast_ntype_int get_type(const Lnast_nid& nid) const;
  void set_type(const Lnast_nid& nid, Lnast_ntype::Lnast_ntype_int t);
  std::string_view get_name(const Lnast_nid& nid) const;
  void set_name(const Lnast_nid& nid, std::string_view name);
  // Copy an already-interned name between Lnasts in the same compile. All
  // Lnasts on the active thread share active_name_pool(), so this avoids a
  // resolve + hash/intern round trip in staging-tree rebuilds.
  void set_name_id(const Lnast_nid& nid, int32_t id);

  // Interned int32 name id of a node (0 when unnamed). This is the value passes
  // should compare / use as a map key instead of the resolved string: negative
  // ⇒ SSA temp, positive ⇒ ordinary name, and equality of ids ⇔ equality of
  // names (intern dedups). get_name(nid) resolves the same id back to a string.
  int32_t get_name_id(const Lnast_nid& nid) const;
  // Intern a bare string to its id (for building int-keyed lookups off names
  // that are not yet on a node). Same dedup/sign rules as set_name.
  int32_t intern_name(std::string_view name) const { return name_pool_->intern(name); }
  // Resolve an id back to its string (edge use: tolg lowering, diagnostics).
  std::string_view resolve_name(int32_t id) const { return name_pool_->resolve(id); }
  // The interner shared by every Lnast on the current thread (= one per
  // single-threaded compile). New Lnasts default their name pool to this so
  // node-name ids stay valid as trees move between Lnasts within a compile.
  static const std::shared_ptr<Lnast_name_pool>& active_name_pool();

  // Move a tree built on another thread into `pool`. Name ids are
  // pool-relative, so rewrite each distinct old id once and then retarget the
  // Lnast. This is used when parallel source parsing publishes units into the
  // single-threaded compile closure.
  void rehome_name_pool(const std::shared_ptr<Lnast_name_pool>& pool);

  // Parsed value of a `const` node's literal text, parsed ONCE per distinct
  // literal and memoized on this Lnast (const_value_cache_). Constants live in
  // the tree as pyrope text and Dlop::from_pyrope is shln-heavy, so re-parsing
  // the same literal on every pass/operand access dominated big-module compiles.
  // Pass the node's text (get_name(nid)); throws like from_pyrope on a malformed
  // literal (callers that tolerate non-numeric text must catch, as before).
  absl::flat_hash_map<std::string, std::string> top_level_import_bindings() const;
  const Dlop& get_const_value(std::string_view const_text) const;

  // ── source provenance ──────────────────────────────────────────
  // The old per-node `lnast.loc` struct + `lnast.fname` string attributes are
  // gone; one uint64 SourceId (hhds::attrs::srcid) resolved through the
  // locator below replaces both.
  // Copy a node or subtree from this LNAST, rehoming source spans in the destination.
  Lnast_nid copy_node(const Lnast_nid& src, Lnast& dst, const Lnast_nid& parent) const;
  void copy_subtree(const Lnast_nid& src, Lnast& dst, const Lnast_nid& parent) const;

  hhds::Source_locator& source_locator() noexcept { return srcloc_; }
  const hhds::Source_locator& source_locator() const noexcept { return srcloc_; }

  hhds::SourceId get_srcid(const Lnast_nid& nid) const;
  void set_srcid(const Lnast_nid& nid, hhds::SourceId id);

  hhds::SourceId pending_srcid() const noexcept { return pending_srcid_; }
  void set_pending_srcid(hhds::SourceId id) noexcept { pending_srcid_ = id; }

  // Def-bearing node kinds carry a SourceId; operand refs/consts and pure
  // structure (stmts, type subtrees) carry nothing — the provenance of an
  // operand is the provenance of its defining node.
  static bool srcid_carries(Lnast_ntype::Lnast_ntype_int t) {
    return !(Lnast_ntype::is_ref(t) || Lnast_ntype::is_const(t) || Lnast_ntype::is_invalid(t) || Lnast_ntype::is_stmts(t) || Lnast_ntype::is_type(t));
  }

  // Resolved diagnostic span / secondary anchors for a node, at emit time.
  // Null span / empty notes when the node carries no (resolvable) srcid.
  livehd::diag::Span span_of(const Lnast_nid& nid) const;
  std::vector<livehd::diag::Note> notes_of(const Lnast_nid& nid, std::string_view message = "related source") const;

  // Like span_of, but when `nid` carries no resolvable SourceId (a ref/const
  // operand, a stmts/type node, or a node the parser minted no location for)
  // it walks UP to the nearest ancestor that does. A diagnostic anchored on an
  // operand child thus reports the enclosing statement's line instead of
  // nothing — the closest real source location beats a null span. Still null
  // only when neither the node nor any ancestor carries a location.
  livehd::diag::Span span_of_nearest(const Lnast_nid& nid) const;

  // set_data: write-side helpers used by add_child / set_root. On the
  // read side, callers go through get_type/get_name.
  void set_data(const Lnast_nid& nid, Lnast_ntype::Lnast_ntype_int type);
  void set_data(const Lnast_nid& nid, const Lnast_node& n);

  // ── module metadata ─────────────────────────────────────────────────────
  std::string_view get_top_module_name() const { return top_module_name; }
  void record_inline_site(const std::string& tag, const Lnast& callee, const std::string& site);
  void record_carry_seed(const std::string& name, std::string seed);
  [[nodiscard]] std::string diagnostic_name(std::string_view name) const;

  // ── lambda kind (stamped by func_extract on extracted trees) ───
  std::string_view get_lambda_kind() const noexcept { return lambda_kind_; }
  // Test identity is declared by the frontend's test/test_name attributes.
  [[nodiscard]] bool is_test() const { return test_name_.has_value(); }
  [[nodiscard]] std::string_view test_name() const { return test_name_ ? std::string_view(*test_name_) : std::string_view{}; }
  void set_test_name(std::string_view name) { test_name_.emplace(name); }

  void set_lambda_kind(std::string_view kind) { lambda_kind_ = kind; }

  // ── Origin and timing flags (user ruling 2026-09-28 (22)). Two flags with
  // two meanings; every consumer must pick the right one:
  //  * verilog_origin -- the unit was READ FROM VERILOG by the native slang
  //    reader. An internal flag no Pyrope source can set; it selects the
  //    Verilog SEMANTICS the reader's LNAST relies on, e.g. raw-bit storage of
  //    a signed element and of a reg initializer, Verilog widths for a concat
  //    destination, lane or bit-select of a named bundle, an unresolved read
  //    that wires X, no runtime array bounds assert, clock/reset ports never
  //    auto-wired, a constant clock tie-off, parameter provenance, the writer's
  //    lambda kind and generic header (grep is_verilog_origin for the full
  //    list). Pyrope regenerated from such a unit does NOT inherit it, so
  //    prp_writer spells those semantics out.
  //  * skip_timecheck (`::[timecheck=false]`; inou.slang stamps it unless
  //    `compile.slang.timecheck=true`) -- TIMING only: the landing-cycle /
  //    cycle-mix / `stage[N]` checks (including a `stage[N]` over a pipe/mod
  //    call), the same-cycle wire-ring (combinational loop) check, an undriven
  //    wire reading X, and every plain `reg` being cycle-0 state.
  // is_timecheck_off() is the TIMING test (either flag): a Verilog-read unit
  // needs those relaxations as semantics (a Verilog flop is state) even when
  // the slang knob re-enables upass/timecheck, which keys on skip_timecheck
  // alone.
  // A performance fast path meant for generated SSA-shaped code may key on
  // is_timecheck_off() too, as long as the result is the same either way.
  // In-memory; propagated on clone and persisted by the compile cache and the
  // ln: manifest.
  bool is_verilog_origin() const noexcept { return verilog_origin_; }
  void set_verilog_origin(bool v) { verilog_origin_ = v; }
  bool is_timecheck_off() const noexcept { return verilog_origin_ || skip_timecheck_; }
  bool needs_stream_ssa() const noexcept { return stream_ssa_; }
  void set_stream_ssa(bool v) noexcept { stream_ssa_ = v; }
  const absl::flat_hash_set<std::string>& stream_ssa_names() const noexcept { return stream_ssa_names_; }
  void set_stream_ssa_names(absl::flat_hash_set<std::string> names) { stream_ssa_names_ = std::move(names); }
  void note_register_source(std::string companion, std::string source) {
    register_sources_.insert_or_assign(std::move(companion), std::move(source));
  }
  std::string_view register_source(std::string_view name) const {
    const auto it = register_sources_.find(name);
    return it == register_sources_.end() ? name : std::string_view{it->second};
  }
  const auto& register_sources() const { return register_sources_; }

  void note_ssa_demoted(std::string demoted, std::string base) { ssa_demoted_.insert_or_assign(std::move(demoted), std::move(base)); }
  // The base a demoted SSA version was minted for, or "" (see ssa_demoted_).
  std::string_view ssa_demoted_base(std::string_view name) const {
    const auto it = ssa_demoted_.find(name);
    return it == ssa_demoted_.end() ? std::string_view{} : std::string_view{it->second};
  }
  const absl::flat_hash_map<std::string, std::string>& get_ssa_demoted() const noexcept { return ssa_demoted_; }

  // ── explicit lgraph/module name override (`::[lg="name"]`) ──────
  std::string_view get_lg_name() const noexcept { return lg_name_; }
  void set_lg_name(std::string_view name) { lg_name_ = name; }
  // Effective artifact name = the mangled, always-unique top_module_name
  // (`file.entity`). This is the GraphIO/library key AND the `import("file.entity")`
  // key, so two files may define the same simple module name without colliding
  // (Pyrope keeps the hierarchical `file.mod`; Verilog is where names must flatten).
  // The `lg="…"` override no longer drives the internal name — a flat, legal
  // Verilog module name is derived at emission time (see Cgen_verilog flat_module_name):
  // the entity alone when unique, else the sanitized `file_entity`. `lg_name_` is
  // still parsed/stored for backward compatibility but is inert for naming.
  std::string_view get_graph_name() const noexcept { return std::string_view(top_module_name); }

  // ── tolg phase memo ───────────────────────────────────────────────────────
  // Lazily-filled cache of the pure tree-scan analyses upass.tolg runs while
  // registering GraphIO and lowering (whether the tree declares a reg / a reg
  // needing reset / an initialized reg-array, and the unquoted callee names).
  // Each is a deterministic function of this (immutable-during-tolg) tree, yet
  // the analyses are otherwise re-walked once per phase (register_io + run) and
  // once per ancestor that reaches this module as a clock/reset callee. The
  // cache collapses all of that to a single walk. Fresh clones re-derive the
  // facts lazily. The compact compile cache preserves both the direct
  // declaration facts and the registry-derived transitive ABI facts because a
  // graph-restored mod/pipe intentionally has a metadata-only body. Re-scanning
  // that stub cannot rediscover state/activation in its restored descendants.
  Tolg_scan_cache& tolg_scan_cache() const noexcept { return tolg_scan_cache_; }
  std::optional<bool> tolg_declares_reg() const noexcept { return tolg_scan_cache_.declares_reg; }
  std::optional<bool> tolg_declares_reset_reg() const noexcept { return tolg_scan_cache_.declares_reset_reg; }
  void set_tolg_declares_reg(bool value) const noexcept { tolg_scan_cache_.declares_reg = value; }
  void set_tolg_declares_reset_reg(bool value) const noexcept { tolg_scan_cache_.declares_reset_reg = value; }
  std::optional<bool> tolg_needs_clock() const noexcept { return tolg_scan_cache_.needs_clock; }
  std::optional<bool> tolg_needs_reset() const noexcept { return tolg_scan_cache_.needs_reset; }
  std::optional<bool> tolg_activation_capable() const noexcept { return tolg_scan_cache_.activation_capable; }
  void set_tolg_needs_clock(bool value) const noexcept { tolg_scan_cache_.needs_clock = value; }
  void set_tolg_needs_reset(bool value) const noexcept { tolg_scan_cache_.needs_reset = value; }
  void set_tolg_activation_capable(bool value) const noexcept { tolg_scan_cache_.activation_capable = value; }
  // A comb that a fluid stage calls, directly or not, and that asserts: a hidden input tells it when the stage commits.
  bool tolg_holds_checks() const noexcept { return tolg_scan_cache_.holds_checks; }
  void set_tolg_holds_checks(bool value) const noexcept { tolg_scan_cache_.holds_checks = value; }
  // Whether a `cassert` node is an `assert`, `assert_always` or `assume`: an obligation of the design, and not an
  // elaboration check, an unchecked constraint, or one of the markers that share the node type.
  [[nodiscard]] bool is_assertion(const Lnast_nid& nid) const;
  // Whether a `cassert` node is a marker: from it to the end of its block, assertions are made only when its operand
  // (the commit of a fluid stage) is true.
  [[nodiscard]] bool is_commit_marker(const Lnast_nid& nid) const;
  // Whether the body, or one it calls, asserts something of the design (for a simulation:
  // uPass_function_registry::keep_checks).
  std::optional<bool> asserts() const noexcept { return tolg_scan_cache_.asserts; }
  void set_asserts(bool value) const noexcept { tolg_scan_cache_.asserts = value; }
  std::optional<bool> tolg_declares_clearable() const noexcept { return tolg_scan_cache_.declares_clearable; }
  std::optional<bool> tolg_clear_down() const noexcept { return tolg_scan_cache_.clear_down; }
  std::optional<bool> tolg_needs_clear() const noexcept { return tolg_scan_cache_.needs_clear; }
  void set_tolg_declares_clearable(bool value) const noexcept { tolg_scan_cache_.declares_clearable = value; }
  void set_tolg_clear_down(bool value) const noexcept { tolg_scan_cache_.clear_down = value; }
  void set_tolg_needs_clear(bool value) const noexcept { tolg_scan_cache_.needs_clear = value; }
  const std::optional<std::string>& tolg_valid_summary() const noexcept { return tolg_scan_cache_.valid_summary; }
  void set_tolg_valid_summary(std::string value) const { tolg_scan_cache_.valid_summary = std::move(value); }
  const std::optional<std::string>& tolg_valid_ports() const noexcept { return tolg_scan_cache_.valid_ports; }
  void set_tolg_valid_ports(std::string value) const { tolg_scan_cache_.valid_ports = std::move(value); }

  // ── deferred template (stamped by func_extract; cleared on a
  //     specialized clone). True ⇒ no LGraph at definition time. ───────────
  bool is_template() const noexcept { return template_; }
  void set_template(bool t) noexcept { template_ = t; }

  // ── interface-only unit: a Verilog `(* blackbox *)` module. tolg declares its
  //     GraphIO (ports, widths) but builds no body, so an instance of it stays an
  //     opaque Sub for the rest of the flow (a hard macro, a vendor primitive). ──
  bool is_blackbox() const noexcept { return blackbox_; }
  void set_blackbox(bool b) noexcept { blackbox_ = b; }

  // ── pre-elaborated import (loaded post-upass; skip re-elaboration) ─────────
  bool is_pre_elaborated() const noexcept { return pre_elaborated_; }
  void set_pre_elaborated(bool v) noexcept { pre_elaborated_ = v; }

  // ── converged in an earlier import_defer round (skip the re-walk) ──────────
  bool is_upass_converged() const noexcept { return upass_converged_; }
  void set_upass_converged(bool v) noexcept { upass_converged_ = v; }

  bool is_graph_restored() const noexcept { return graph_restored_; }
  void set_graph_restored(bool v) noexcept { graph_restored_ = v; }

  const std::vector<std::string>& get_minters() const noexcept { return minters_; }
  void add_minter(std::string_view name) {
    if (std::find(minters_.begin(), minters_.end(), name) == minters_.end()) {
      minters_.emplace_back(name);
    }
  }

  // ── `::[timecheck=false]` (also stamped by inou.slang); see is_timecheck_off
  bool get_skip_timecheck() const noexcept { return skip_timecheck_; }
  void set_skip_timecheck(bool t) noexcept { skip_timecheck_ = t; }
  // ── `::[validcheck=false]`: the invalid-read check is off.
  // is_validcheck_off() also holds for every Verilog-origin unit.
  bool get_skip_validcheck() const noexcept { return skip_validcheck_; }
  void set_skip_validcheck(bool t) noexcept { skip_validcheck_ = t; }
  // A fluid unit's payloads are don't-care wherever its handshake valid is
  // false, so the invalid-read check never applies to it; a raw
  // fluid body (`fluidcheck=false`) is checked as a `mod` is.
  bool is_validcheck_off() const noexcept { return verilog_origin_ || skip_validcheck_ || (fluid_ && !skip_fluidcheck_); }
  // ── A `fluid` lambda (see fluid_)
  bool is_fluid() const noexcept { return fluid_; }
  void set_fluid(bool f) noexcept { fluid_ = f; }
  // ── `::[fluidcheck=false]`, a raw fluid body (see skip_fluidcheck_)
  bool get_skip_fluidcheck() const noexcept { return skip_fluidcheck_; }
  void set_skip_fluidcheck(bool t) noexcept { skip_fluidcheck_ = t; }
  bool is_raw_fluid() const noexcept { return fluid_ && skip_fluidcheck_; }

  // ── external (blackbox) modules instantiated by this unit ─────────────────
  // Stamped by inou.slang for slang UninstantiatedDef instances
  // (--ignore-unknown-modules): callee names with no definition in this
  // compile. The pyrope re-emission imports them like emitted submodules.
  void add_external_module(std::string_view name) {
    if (!has_external_module(name)) {
      external_modules_.emplace_back(name);
    }
  }
  bool has_external_module(std::string_view name) const {
    return std::find(external_modules_.begin(), external_modules_.end(), name) != external_modules_.end();
  }
  const std::vector<std::string>& get_external_modules() const noexcept { return external_modules_; }

  // Packages this unit references by NAME (`pkg.PARAM` provenance refs kept
  // symbolic instead of folded). The pyrope re-emission adds one
  // `const pkg = import("pkg")` per entry at file top scope, exactly like an
  // external module, so the dotted refs resolve on recompile.
  void add_imported_package(std::string_view name) {
    if (std::find(imported_packages_.begin(), imported_packages_.end(), name) == imported_packages_.end()) {
      imported_packages_.emplace_back(name);
    }
  }
  const std::vector<std::string>& get_imported_packages() const noexcept { return imported_packages_; }

  // A NAMESPACE unit of only `pub comptime const` exports (a slang package the
  // provenance flow emits). The prp_writer renders it straight from the pub
  // list/values (`pub comptime const NAME = VALUE`) — the general const path
  // drops a comptime const's folded value to `= 0`.
  void set_package_unit(bool v = true) noexcept { is_package_unit_ = v; }
  bool is_package_unit() const noexcept { return is_package_unit_; }

  // Package-unit provenance riders (in-memory, set by the slang reader):
  // - a const's DEFINING EXPRESSION as pyrope text (`TXFMA_B19 - TXFMA_B24`) —
  //   the writer prints it instead of the folded value. pub_values_ always
  //   keeps the FOLDED literal (the import/namespace bind machinery consumes
  //   it), so recompile semantics never depend on the expression text.
  // - a const's TYPE as pyrope text (`u5`, `s10`) when the SV source declared
  //   an explicit width — the writer prints `pub comptime const X:u5 = …`.
  void set_package_const_exprs(absl::flat_hash_map<std::string, std::string> m) { package_const_exprs_ = std::move(m); }
  const absl::flat_hash_map<std::string, std::string>& get_package_const_exprs() const noexcept { return package_const_exprs_; }
  void set_package_const_types(absl::flat_hash_map<std::string, std::string> m) { package_const_types_ = std::move(m); }
  const absl::flat_hash_map<std::string, std::string>& get_package_const_types() const noexcept { return package_const_types_; }

  // IO ports whose SV dim named a package param (`input [VPU_FCMD_SZ-1:0] cmd`):
  // port name → the imported alias text (`vpu_defs_pkg.VPU_FCMD_SZ_T`) the
  // pyrope re-emission prints instead of the concretized `u7` (in-memory only;
  // the LNAST type slot keeps prim_type_int so every other consumer is
  // unchanged).
  void add_io_type_name(std::string_view port, std::string_view alias) { io_type_names_.emplace(std::string(port), std::string(alias)); }
  const absl::flat_hash_map<std::string, std::string>& get_io_type_names() const noexcept { return io_type_names_; }

  // Declared range of a scalar `pub type` alias of THIS unit, read from its
  // `declare(member, prim_type_int(max,min), 'type')` statement — the single
  // source of truth. A type's range is structural, so it is never stored
  // alongside the tree: it used to be duplicated into pub_values as a packed
  // "MAX|MIN" string (and that string, replayed as a `const`, could not be
  // parsed back by Dlop::from_pyrope, which is what broke `ln:` reuse of any
  // package with a `pub type`). False when `member` is not a scalar type
  // export — a tuple/opaque alias, or a width the declare left prim_type_none.
  bool pub_type_face(std::string_view member, std::string& max_txt, std::string& min_txt) const {
    bool is_type = false;
    for (const auto& p : get_pub_list()) {
      if (p.name == member) {
        is_type = p.kind == "type";
        break;
      }
    }
    if (!is_type) {
      return false;
    }
    auto root = get_root();
    for (auto c = get_child(root); !c.is_invalid(); c = get_sibling_next(c)) {
      if (get_type(c) != Lnast_ntype::Lnast_ntype_stmts) {
        continue;
      }
      for (auto s = get_child(c); !s.is_invalid(); s = get_sibling_next(s)) {
        if (!Lnast_ntype::is_declare(get_type(s))) {
          continue;
        }
        auto n0 = get_child(s);
        if (n0.is_invalid() || !Lnast_ntype::is_ref(get_type(n0)) || get_name(n0) != member) {
          continue;
        }
        auto t0 = get_sibling_next(n0);
        if (t0.is_invalid() || get_type(t0) != Lnast_ntype::Lnast_ntype_prim_type_int) {
          return false;
        }
        auto m0 = get_child(t0);
        auto m1 = m0.is_invalid() ? m0 : get_sibling_next(m0);
        if (m1.is_invalid()) {
          return false;
        }
        max_txt = std::string(get_name(m0));
        min_txt = std::string(get_name(m1));
        return true;
      }
    }
    return false;
  }

  // ── DCE mark-only mode (upass runner, lg-only flows) ──────────────────────
  // Statement nids the post-walk DCE proved dead when the rewritten LNAST is
  // consumed ONLY by lnast.tolg and then dropped: tolg skips them instead of
  // the runner paying a full staging-tree rebuild. Keyed by Node_class
  // class_index into the CURRENT body; any body swap invalidates the ids
  // (replace_body clears / transfers from staging accordingly).
  void set_dce_dead_stmts(absl::flat_hash_set<int64_t>&& s) noexcept { dce_dead_stmts_ = std::move(s); }
  bool is_dce_dead(const Lnast_nid& nid) const { return !dce_dead_stmts_.empty() && dce_dead_stmts_.contains(nid.get_class_index().value); }
  // Generic type-parameter names (`<T, U>`), bound per call site (comb
  // splice re-types `a:T` params; mod/pipe specialization injects them).
  void set_generics(std::vector<std::string> g) { generics_ = std::move(g); }
  bool has_generics() const noexcept { return !generics_.empty(); }
  const std::vector<std::string>& get_generics() const noexcept { return generics_; }
  void set_generic_defaults(std::vector<std::string> g) { generic_defaults_ = std::move(g); }
  const std::vector<std::string>& get_generic_defaults() const noexcept { return generic_defaults_; }

  // ── pub export list (recorded by prp2lnast on file-level trees) ─
  const std::vector<Lnast_pub_entry>& get_pub_list() const noexcept { return pub_list_; }
  void add_pub(std::string_view name, std::string_view kind, hhds::SourceId srcid = 0, std::string_view lg = {}) {
    pub_list_.push_back({std::string(name), std::string(kind), srcid, std::string(lg)});
  }
  void add_streamed_lambda(std::shared_ptr<Lnast> ln) { streamed_lambda_lnasts_.emplace_back(std::move(ln)); }
  const std::vector<std::shared_ptr<Lnast>>& streamed_lambdas() const noexcept { return streamed_lambda_lnasts_; }
  std::vector<std::shared_ptr<Lnast>> take_streamed_lambdas() { return std::move(streamed_lambda_lnasts_); }
  // Folded pub-value leaves (set by uPass_constprop at file-walk completion).
  const std::vector<std::pair<std::string, std::string>>& get_pub_values() const noexcept { return pub_values_; }
  void set_pub_values(std::vector<std::pair<std::string, std::string>> v) { pub_values_ = std::move(v); }

  // ── I/O metadata side-channel (set by the SSA upass when ssa:1) ─────────
  const Lnast_tree_io& io_meta() const noexcept { return io_meta_; }
  Lnast_tree_io& io_meta() noexcept { return io_meta_; }

  // ── Bitwidth metadata side-channel (set by uPass_bitwidth::end_run) ──────
  const Lnast_bitwidth_meta& bw_meta() const noexcept { return bw_meta_; }
  Lnast_bitwidth_meta& bw_meta() noexcept { return bw_meta_; }

  // ── name predicates (work off the textual name only) ────────────────────
  // Compiler SSA temporaries are `%`-prefixed (`%<hash>_<n>`) — `%` is
  // parser-impossible, so a temp never collides with a user identifier (and a
  // user-written `___6` is now an ordinary, scope-checked name). PREFIX test
  // only — never matches the user-SSA *infix* `<base>___ssa_<N>` (that starts
  // with the user base, not `%`).
  static bool is_tmp(std::string_view name) { return !name.empty() && name[0] == '%'; }
  // Sign-test overload over an interned name id (see get_name_id): the SSA
  // `%`-prefix is encoded in the id's sign at intern time, so this is the fast
  // path — no string resolve, no per-char scan. Equivalent to
  // is_tmp(get_name(nid)) but cheaper.
  static bool is_tmp(int32_t name_id) { return name_id < 0; }

  // User ruling 2026-09-28 (29): the integer encoding of an `enum NAME = (…)`
  // (an unsigned integer as wide as its widest entry value) rides a hidden
  // scalar type alias that prp2lnast declares next to it,
  // `declare(__enum_NAME, prim_type_int(max, min), 'type')`, so a port, `reg`
  // or local typed `:NAME` finds a width the way `type Byte = u8` gives one.
  static std::string enum_encoding_type(std::string_view enum_name) { return std::format("__enum_{}", enum_name); }
  static bool is_enum_encoding_type(std::string_view name) { return name.starts_with("__enum_"); }

  // Stable id of the statement "shape" around a tmp ref: FNV-1a over the
  // parent's node type name plus every *other* child's leaf kind+text.
  // Deterministic across processes/platforms (unlike absl/std hashing), so
  // names derived from it survive recompiles and unrelated source edits —
  // the basis of the hash-named tmps `%<hash>_<n>` (builder fallback
  // stabilization) and `%<hash>_i<n>` (inline/unroll rename). Repeats of
  // the same hash within one lnast are disambiguated by the caller's
  // occurrence counter, so cross-site hash collisions only cost stability,
  // never uniqueness. `remap` (optional) translates sibling texts that are
  // themselves being renamed, so a hash never inherits another tmp's
  // unstable old name.
  uint32_t tmp_site_hash(const Lnast_nid& ref_nid, const absl::flat_hash_map<std::string, std::string>* remap = nullptr) const;

  // ── print / dump ────────────────────────────────────────────────────────
  // print: pretty box-drawing tree for humans (hhds Tree::print).
  //   Not round-trippable. node_text shows "type: name".
  // dump: structured text via hhds Tree::write_dump. node_text holds just the
  //   variable name; type comes from the type column. Per-node loc/fname ride
  //   as @(loc=..,fname=..).
  void print(std::ostream& os, const Lnast_nid& root_nid) const;
  void print(std::ostream& os) const { print(os, get_root()); }
  void print() const { print(std::cout, get_root()); }

  void dump(std::ostream& os) const;
  void dump(const std::string& filename) const;
  void dump() const { dump(std::cout); }

  template <typename... Args>
  static void info(std::format_string<Args...> format, Args&&... args) {
    auto txt = std::format(format, std::forward<Args>(args)...);
    std::print("info:{}\n", txt);
  }
  static void info(std::string_view txt) { std::print("info:{}\n", txt); }

  class error : public std::runtime_error {
  public:
    template <typename... Args>
    error(std::format_string<Args...> format, Args&&... args) : std::runtime_error(std::format(format, std::forward<Args>(args)...)) {
      std::print("error:lnast {}\n", what());
      throw std::runtime_error(std::string(what()));
    }
    error(std::string_view txt) : std::runtime_error(std::string(txt)) {
      std::print("error:lnast {}\n", what());
      throw std::runtime_error(std::string(what()));
    }
  };
};
