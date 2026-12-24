// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#pragma once

#include <cstdint>
#include <format>
#include <iostream>
#include <memory>
#include <optional>
#include <stack>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "hlop/dlop.hpp"
#include "lnast.hpp"
#include "upass_utils.hpp"

namespace upass {

struct Lnast_manager {
public:
  explicit Lnast_manager(const std::shared_ptr<Lnast>& ln) : lnast(ln) {
    nid_stack = {};
    current_nid = lnast->get_root();
  }
  virtual ~Lnast_manager() = default;
  Lnast_manager() = delete;

  auto get_top_module_name() { return lnast->get_top_module_name(); }
  const std::shared_ptr<Lnast>& get_lnast() const { return lnast; }

  void move_to_nid(const Lnast_nid& nid) { current_nid = nid; }

  // Best-effort source span for a diagnostic emitted from the current cursor.
  // This is THE common entry point for diag spans in the per-op passes —
  // prefer it over a raw `get_lnast()->span_of(get_current_nid())`, which is
  // null whenever the cursor sits on a ref/const operand (no SourceId) or has
  // run off the end of a sibling walk. Resolution order:
  //   1. the cursor node itself, then its nearest srcid-bearing ANCESTOR
  //      (span_of_nearest) — an operand child reports its enclosing statement;
  //   2. when the cursor has gone INVALID (the classic `while (move_to_sibling())`
  //      exit), the node we descended from (nid_stack top) and its ancestors.
  // Null only when neither the cursor's subtree root nor any ancestor carries a
  // location. The closest real source line always beats a null span.
  livehd::diag::Span current_span() const {
    if (!lnast) {
      return {};
    }
    Lnast_nid anchor = current_nid;
    if (anchor.is_invalid() && !nid_stack.empty()) {
      anchor = nid_stack.top();
    }
    return lnast->span_of_nearest(anchor);
  }

  // Returns a string_view backed by the persistent attribute store, so it
  // stays valid until the LNAST mutates that node's text. Cheaper than
  // copying. While an inline frame is active (push_source) the name of a
  // *ref* node is rewritten with the frame's per-call-site tag so callee
  // variables don't collide with caller (or other call-site) names. const
  // names (literals / attr-keys) are never rewritten. The rewritten string
  // is interned so the view stays valid.
  std::string_view current_text() const {
    auto raw = lnast->get_name(current_nid);
    if (!Lnast_ntype::is_ref(lnast->get_type(current_nid))) {
      return raw;
    }
    if (iteration_state_count_ && !is_tuple_field_key(current_nid) && !is_call_arg_key(current_nid)) {
      if (auto local = iteration_variable(raw); !local.empty()) {
        return local;
      }
    }
    if (active_tag_.empty()) {
      // No tag → normally raw (the common, non-inlined case). Exception: a
      // *top-level* loop iteration frame (push_iteration) keeps the tag empty
      // but sets a fresh per-iteration salt so the body can be re-walked once
      // per iteration. Rename tmps under that salt so iterations don't collide
      // on `___N`; user vars stay raw (they resolve to the enclosing scope).
      // A synthetic block also has a scope salt, but its operands already
      // name the caller's temporaries. Only an iteration renames them.
      if (!frames_.empty() && frames_.back().iteration && Lnast::is_tmp(raw) && !is_tuple_field_key(current_nid)) {
        return rename_tmp(raw);
      }
      return raw;
    }
    // A tuple-literal field key (`(x = …)` lowers to assign(ref 'x', val) under
    // a tuple_add/concat/set) is a structural label, not a variable. Renaming
    // it (x → <tag>x) would change the bundle's field name and break `t.x`
    // lookups after inlining — leave it raw.
    if (is_tuple_field_key(current_nid)) {
      return raw;
    }
    // A func_call's named-argument / marker key (`v`/`type` of a wrap|sat call,
    // a param name) is a structural label matched by exact string — keep raw so
    // the wrap/sat narrow handler and call resolver still match it after inline.
    if (is_call_arg_key(current_nid)) {
      return raw;
    }
    // Tmps (`%*`) must stay in the tmp namespace — several ops (attr_get dst,
    // etc.) and DCE key on it — so remap to a fresh stable tmp id rather
    // than `<tag>%N`. User vars get the readable `<tag>name`.
    // (The salt keys rename_tmp, so a fresh per-iteration salt under the same
    // tag — push_iteration inside an inlined body — also gives fresh tmps.)
    if (Lnast::is_tmp(raw)) {
      return rename_tmp(raw);
    }
    return intern(make_inlined_name(active_tag_, raw));
  }
  auto current_type() const { return lnast->get_type(current_nid); }

  // Un-renamed name of the current node — for reading a func_call's callee
  // name (a function identifier, not a variable to rename) even inside an
  // active inline frame.
  std::string_view current_raw_text() const { return lnast->get_name(current_nid); }

  // Returns the Lnast_nid of the read cursor. Used by passes that need a
  // stable identity for the current node (e.g. for cross-pass cassert
  // dedup keyed by source location).
  Lnast_nid get_current_nid() const { return current_nid; }

  // Returns a detached copy of a ref/const leaf at the read cursor.
  // Structural nodes are represented by current_type().
  Lnast_node current_node() const {
    const auto type = lnast->get_type(current_nid);
    if (Lnast_ntype::is_ref(type)) {
      // current_text() applies the inline-frame rename for refs.
      return Lnast_node::create_ref(current_text());
    }
    if (Lnast_ntype::is_const(type)) {
      return Lnast_node::create_const(lnast->get_name(current_nid));
    }
    I(Lnast_ntype::is_invalid(type));
    return Lnast_node::create_invalid();
  }

  // Cursor-state snapshot used by the runner to recover from a pass that
  // mishandled its own move_to_* calls (e.g. an exception escaped before
  // move_to_parent). Not a replacement for correct balancing inside each
  // pass — it just keeps one buggy pass from corrupting the rest.
  //
  // We only snapshot `current_nid` and the stack depth: in the balanced
  // (common) case both are unchanged across the pass, and on imbalance the
  // pass can only have *pushed* further than where it started (move_to_parent
  // asserts on underflow). Restore pops back to the saved depth, which is the
  // cheap path — no deque copy per dispatch.
  struct Cursor_state {
    Lnast_nid current;
    std::size_t depth;
  };
  Cursor_state save_cursor() const { return {current_nid, nid_stack.size()}; }
  void restore_cursor(const Cursor_state& s) {
    current_nid = s.current;
    while (nid_stack.size() > s.depth) {
      nid_stack.pop();
    }
  }

  // ── Inline source frames (1i) ───────────────────────────────────────────
  // push_source swaps the active read tree to `callee` (a body that lives in
  // some other Lnast, e.g. a function_registry entry) with a fresh cursor at
  // its root, and activates a per-call-site rename `tag` + `salt`. The caller
  // tree/cursor/tag are saved and restored by pop_source. The callee body is
  // read in place — never copied.
  void push_source(const std::shared_ptr<Lnast>& callee, std::string tag, uint32_t salt) {
    frames_.push_back(Source_frame{lnast, current_nid, std::move(nid_stack), std::move(active_tag_), active_salt_});
    lnast = callee;
    nid_stack = std::stack<Lnast_nid>{};
    current_nid = lnast->get_root();
    active_tag_ = std::move(tag);
    active_salt_ = salt;
  }
  void pop_source() {
    I(!frames_.empty());
    auto& f = frames_.back();
    lnast = std::move(f.tree);
    current_nid = f.saved_cur;
    nid_stack = std::move(f.saved_stack);
    active_tag_ = std::move(f.tag);
    active_salt_ = f.salt;
    iteration_state_count_ -= f.locals.size();
    frames_.pop_back();
  }

  // True while a CONCRETE inline frame is active (push_source with a non-empty
  // rename tag): the body of a callee is being elaborated in place at a real
  // call site, with its params bound to actuals. The abstract template
  // definition walk (func_extract diagnostics) and plain scratch emits
  // (push_source with an empty tag) leave the tag empty. Lets a pass tell a
  // genuine concrete-call fold (where a leftover nil is a real error) apart
  // from an unbound-param template walk (where nils are placeholders).
  bool in_inline_frame() const { return !active_tag_.empty(); }

  // The callee body of the innermost CONCRETE inline frame (the tree whose
  // names carry the rename tag), looking through scratch emits / iteration
  // re-walks stacked on top of it; nullptr outside any inline frame. Its top
  // module name is the lexical scope a bare call inside that body resolves in
  // — the callee's own file, never the caller's.
  const Lnast* inline_frame_lnast() const {
    if (!active_tag_.empty()) {
      return lnast.get();
    }
    for (auto it = frames_.rbegin(); it != frames_.rend(); ++it) {
      if (!it->tag.empty()) {
        return it->tree.get();
      }
    }
    return nullptr;
  }

  // The source spelling of a variable `name` (diagnostics): an inlined
  // callee's `<tag>o` is the user's `o`, both inside its frame and from the
  // caller's side of the splice (the prologue binding `inl3_b`, an output read
  // back). Inline tags are `inl<salt>_` (see make_inlined_name's callers).
  static std::string_view user_name(std::string_view name) {
    // `r__next` / `r__next3`: the written value of the register `r`
    // (upass/ssa/program_order.cpp).
    if (const auto pos = name.rfind("__next");
        pos != std::string_view::npos && pos > 0 && name.find_first_not_of("0123456789", pos + 6) == std::string_view::npos) {
      name = name.substr(0, pos);
    }
    // `r__carry_next`: `r` inside the body of a rolled loop.
    if (constexpr std::string_view carry = "__carry_next"; name.ends_with(carry)) {
      name.remove_suffix(carry.size());
    }
    for (;;) {
      std::size_t i = 3;
      if (!name.starts_with("inl") || name.size() <= i || name[i] < '0' || name[i] > '9') {
        return name;
      }
      while (i < name.size() && name[i] >= '0' && name[i] <= '9') {
        ++i;
      }
      if (i + 1 >= name.size() || name[i] != '_') {
        return name;
      }
      name.remove_prefix(i + 1);
    }
  }

  // A register declared by an unrolled outer loop belongs to that
  // iteration even when an inner loop is lifted into a separate body.
  std::string_view iteration_variable(std::string_view raw) const {
    if (iteration_state_count_ && !Lnast::is_tmp(raw)) {
      for (auto frame = frames_.rbegin(); frame != frames_.rend() && frame->iteration; ++frame) {
        for (const auto& local : frame->locals) {
          // The frontend emits record field type specs as dotted refs.
          // Their root must have the same iteration identity as the reg
          // declaration, or the split leaves lose their shape and driver.
          const bool leaf = raw.size() > local.raw.size() && raw.starts_with(local.raw) && raw[local.raw.size()] == '.';
          if (!leaf && local.raw != raw) {
            continue;
          }
          // A declaration inside a nested block is visible only to that block.
          for (auto n = current_nid; !n.is_invalid(); n = lnast->get_parent(n)) {
            if (n == local.scope) {
              if (leaf) {
                return intern(std::format("{}{}", local.name, raw.substr(local.raw.size())));
              }
              return local.name;
            }
          }
        }
      }
    }
    return {};
  }

  // A lifted body retains source names. Its caller-side ports must bind
  // to the same iteration and inline frame as ordinary operand reads.
  std::string frame_variable(std::string_view raw) const {
    if (auto local = iteration_variable(raw); !local.empty()) {
      return std::string(local);
    }
    return active_tag_.empty() ? std::string(raw) : make_inlined_name(active_tag_, raw);
  }

  // Outlined definitions belong to the receiving module, even when their
  // source is currently borrowed from an inlined generic function.
  std::string outlining_owner() const { return std::string((frames_.empty() ? lnast : frames_.front().tree)->get_top_module_name()); }

  // The unit being walked (the tree its io ports belong to), even while a
  // scratch emit or an inline frame has swapped the active read tree.
  const std::shared_ptr<Lnast>& unit_lnast() const { return frames_.empty() ? lnast : frames_.front().tree; }

  // Re-enter the CURRENT tree at the CURRENT cursor under a fresh rename salt,
  // keeping the active tag — used by the runner's comptime loop unroller to
  // re-walk a loop body once per iteration. The fresh salt gives each
  // iteration its own tmp-rename namespace and block-scope ids (current_text /
  // current_scope_uid key off the salt), so re-walks of the same subtree don't
  // collide; the unchanged tag keeps the body's user/outer vars resolving to
  // the enclosing scope. Balanced by pop_source (restores tree/cursor/tag/salt
  // and the saved nid-stack). The salt should come from `++inline_seq_` so it
  // never collides with an inline frame's salt and is never 0.
  void push_iteration(uint32_t salt) {
    frames_.push_back(Source_frame{lnast, current_nid, std::move(nid_stack), active_tag_, active_salt_});
    nid_stack = std::stack<Lnast_nid>{};
    active_salt_ = salt;
    frames_.back().iteration = true;
    // lnast, current_nid, active_tag_ deliberately unchanged.
  }

  // A state declaration in an unrolled body creates a distinct register per
  // iteration. A reference to a register declared outside retains its name.
  void bind_iteration_state(std::string_view suffix) {
    if (frames_.empty() || !frames_.back().iteration) {
      return;
    }
    const auto var = lnast->get_first_child(current_nid);
    const auto type = var.is_invalid() ? var : lnast->get_sibling_next(var);
    const auto mode = type.is_invalid() ? type : lnast->get_sibling_next(type);
    if (mode.is_invalid() || !Lnast_ntype::is_const(lnast->get_type(mode))) {
      return;
    }
    const auto kind = lnast->get_name(mode);
    if (kind != "reg" && kind != "latch" && !kind.starts_with("reg ")) {
      return;
    }
    const auto raw = lnast->get_name(var);
    frames_.back().locals.push_back({std::string(raw), intern(std::format("{}{}{}", active_tag_, raw, suffix)), lnast->get_parent(current_nid)});
    ++iteration_state_count_;
  }

  // Scope identity for nid-keyed pass state (constprop block scopes). Plain
  // class_index collides across the caller/callee trees during a source
  // swap; mixing the frame salt into the high bits keeps frames distinct.
  // salt 0 (no active frame) reproduces the bare class_index.
  uint64_t current_scope_uid() const {
    const uint64_t ci = static_cast<uint64_t>(current_nid.get_class_index().value);
    return (static_cast<uint64_t>(active_salt_) << 40) ^ ci;
  }

  // Builds the inlined name for `raw` under `tag` (refs only). Uniform
  // `<tag><raw>` prefix — a plain [A-Za-z0-9_] identifier that lnastfmt
  // accepts (the `___N` tmp form requires a pure-digit suffix, so a
  // tmp-preserving scheme like `___<tag>N` would be rejected). Exposed
  // static so the runner can synthesize prologue/epilogue binding names
  // that match what current_text() emits for the body. Inlined names are
  // therefore non-tmps; DCE-of-inlined-temporaries is a follow-up.
  static std::string make_inlined_name(std::string_view tag, std::string_view raw) { return std::string(tag) + std::string(raw); }

  // True iff the read cursor has at least one child. Does not move the
  // cursor — safe to call before deciding whether to recurse.
  bool has_child() const { return !lnast->get_child(current_nid).is_invalid(); }

  // Number of direct children of the cursor node. Does not move the cursor.
  // Used by the `store` dispatch arity branch (0 levels ⇒ 2 children ⇒ assign
  // path; ≥1 level ⇒ ≥3 children ⇒ tuple_set path).
  size_t current_num_children() const {
    size_t n = 0;
    for (auto c = lnast->get_child(current_nid); !c.is_invalid(); c = lnast->get_sibling_next(c)) {
      ++n;
    }
    return n;
  }

  // Cursor moves are non-virtual: there are no subclasses of Lnast_manager
  // in-tree, and these are on every per-op pass's hot loop (≈10M+ calls per
  // pass.upass run on xx.prp). Devirtualizing lets the compiler inline the
  // single-pointer body the rest of the codebase actually uses.
  bool move_to_child() {
    nid_stack.push(current_nid);
    current_nid = lnast->get_child(current_nid);
    return !current_nid.is_invalid();
  }

  bool move_to_sibling() {
    if (current_nid.is_invalid()) {
      return false;
    }
    current_nid = lnast->get_sibling_next(current_nid);
    return !current_nid.is_invalid();
  }

  void move_to_parent() {
    I(nid_stack.size() >= 1);
    current_nid = nid_stack.top();
    nid_stack.pop();
  }

  auto get_raw_ntype() const { return lnast->get_type(current_nid); }

  bool is_invalid() const { return current_nid.is_invalid(); }

  bool is_last_child() const {
    if (current_nid.is_invalid()) {
      return false;
    }
    return lnast->is_last_child(current_nid);
  }

protected:
  // Owned (was a const ref) so an inline frame can swap the active read tree
  // to a callee body and restore the caller afterward (1i). Holding a
  // shared_ptr copy is one refcount bump at construction — negligible.
  std::shared_ptr<Lnast> lnast;
  std::stack<Lnast_nid> nid_stack;
  Lnast_nid current_nid;

  // Saved caller state for one level of inline-source nesting.
  struct Iteration_state {
    std::string raw;
    std::string_view name;
    Lnast_nid scope;
  };
  size_t iteration_state_count_{0};
  struct Source_frame {
    std::shared_ptr<Lnast> tree;
    Lnast_nid saved_cur;
    std::stack<Lnast_nid> saved_stack;
    std::string tag;
    uint32_t salt;
    bool iteration{false};
    std::vector<Iteration_state> locals{};
  };
  std::vector<Source_frame> frames_;
  std::string active_tag_;
  uint32_t active_salt_{0};

  // Stable storage for renamed names so current_text()'s string_view stays
  // valid for the manager's lifetime. std::unordered_set is node-based, so
  // element addresses stay stable across rehash and the view never dangles.
  mutable std::unordered_set<std::string> intern_pool_;

  std::string_view intern(std::string&& s) const {
    auto it = intern_pool_.insert(std::move(s)).first;
    return std::string_view(*it);
  }

  // Per-(frame, original-tmp) → fresh-name mapping, consistent within a
  // frame so repeated reads of the same callee tmp resolve identically.
  // tmp_hash_occ_ counts same-hash repeats per manager (= per output lnast)
  // for rename_tmp's `___<hash>_i<n>` ids.
  mutable std::unordered_map<std::string, std::string> tmp_remap_;
  mutable std::unordered_map<uint32_t, uint32_t> tmp_hash_occ_;

  // True when `nid` is the key (child 0) of an `assign` that is a field entry
  // of a tuple_add / tuple_concat — i.e. the `x` in `(x = v)`.
  // Such refs are structural labels and must not be inline-renamed.
  bool is_tuple_field_key(const Lnast_nid& nid) const {
    auto parent = lnast->get_parent(nid);
    if (parent.is_invalid() || !Lnast_ntype::is_store(lnast->get_type(parent))) {
      return false;
    }
    if (lnast->get_first_child(parent) != nid) {
      return false;  // the value side, not the key
    }
    auto gp = lnast->get_parent(parent);
    if (gp.is_invalid()) {
      return false;
    }
    const auto gt = lnast->get_type(gp);
    return gt == Lnast_ntype::Lnast_ntype_tuple_add || gt == Lnast_ntype::Lnast_ntype_tuple_concat;
  }

  // The child-0 ref of a `store` directly under a `func_call` is a named-arg /
  // marker KEY (e.g. `v`/`type` of a `wrap`/`sat` library call, a callee param
  // name, or a `__ref_arg`/`__ufcs_arg` marker) — a structural label matched by
  // exact string, never a local variable. Renaming it under an inline frame
  // (`v` → `inl1_v`) makes the wrap/sat narrow handler and the call resolver
  // miss the key, dropping the narrowed/copy-through value. Keep it raw, like
  // the tuple-field-key exemption above.
  bool is_call_arg_key(const Lnast_nid& nid) const {
    auto parent = lnast->get_parent(nid);
    if (parent.is_invalid() || !Lnast_ntype::is_store(lnast->get_type(parent))) {
      return false;
    }
    if (lnast->get_first_child(parent) != nid) {
      return false;  // the value side, not the key
    }
    auto gp = lnast->get_parent(parent);
    return !gp.is_invalid() && Lnast_ntype::is_func_call(lnast->get_type(gp));
  }

  // Fresh tmp mint for a read under an active rename frame. The fresh name
  // must be unique in the emitted tree yet stable under unrelated source
  // edits — the old global-counter scheme (`___<900000+n>`) renumbered every
  // downstream tmp whenever anything upstream added a rename. Instead the
  // id is `%<site-hash>_i<n>`: the hash of the statement that first reads
  // the tmp (in practice its def — see Lnast::tmp_site_hash), and a per-hash
  // occurrence counter, so the N unrolled copies of one statement get
  // _i0.._iN-1 in walk order. The `_i<digits>` tail keeps the namespace
  // disjoint from frontend names, whose final `_` segment is digits-only
  // (scoped `%<label>_<n>`, stabilized `%<hash>_<n>`) or absent
  // (interim bare `%<digits>`).
  // The node is the destination (first child) of a defining statement, not an operand.
  bool is_def_dst(const Lnast_nid& nid) const {
    const auto parent = lnast->get_parent(nid);
    if (parent.is_invalid() || lnast->get_first_child(parent) != nid) {
      return false;
    }
    const auto t = lnast->get_type(parent);
    return !(t == Lnast_ntype::Lnast_ntype_if || t == Lnast_ntype::Lnast_ntype_unique_if || t == Lnast_ntype::Lnast_ntype_while
             || t == Lnast_ntype::Lnast_ntype_for || t == Lnast_ntype::Lnast_ntype_tick || t == Lnast_ntype::Lnast_ntype_stmts
             || t == Lnast_ntype::Lnast_ntype_top);
  }

  std::string_view rename_tmp(std::string_view raw) const {
    std::string key = std::to_string(active_salt_) + ":" + std::string(raw);
    auto it = tmp_remap_.find(key);
    if (it != tmp_remap_.end()) {
      return std::string_view(it->second);
    }
    if (!is_def_dst(current_nid)) {
      // A READ of a tmp this frame never defined: it was defined by an enclosing iteration frame of the
      // same tree (an outer loop body's value read by an inner loop), or before any frame at all (then
      // it was never renamed). Minting a fresh name here would leave the read undefined.
      for (size_t i = frames_.size(); i-- > 0;) {
        const auto& f = frames_[i];
        const Lnast* inner = i + 1 == frames_.size() ? lnast.get() : frames_[i + 1].tree.get();
        if (f.tree.get() != inner) {
          break;  // crossed an inline call: the enclosing frames' tmps belong to another tree
        }
        if (f.salt == 0) {
          return raw;
        }
        auto outer = tmp_remap_.find(std::to_string(f.salt) + ":" + std::string(raw));
        if (outer != tmp_remap_.end()) {
          return std::string_view(outer->second);
        }
      }
    }
    const auto h = lnast->tmp_site_hash(current_nid);
    std::string fresh = "%" + std::to_string(h) + "_i" + std::to_string(tmp_hash_occ_[h]++);
    auto ins = tmp_remap_.emplace(std::move(key), std::move(fresh)).first;
    return std::string_view(ins->second);
  }
};

}  // namespace upass
