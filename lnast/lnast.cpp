// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "lnast.hpp"

#include <charconv>
#include <format>
#include <fstream>
#include <iostream>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "hash_util.hpp"

namespace {
// Pre-register every Lnast attribute tag at static-init time. The HHDS
// attribute registry is not thread-safe on first-touch — two threads racing
// to register the same tag both find the registry empty and both try to
// insert, tripping the assert in register_tag. Pre-registering before main()
// ensures the lazy `attr()` path on Node_class only takes the early-return
// branch.
struct Lnast_attr_init {
  Lnast_attr_init() {
    // hhds::attrs::name stays the std::string LGraph instance name; lnast trees
    // carry it only transiently on the export clone (int->string for the on-disk
    // `ln:` format). The live in-memory name is the int32 lnast_attrs::lnast_name.
    hhds::register_attr_tag<hhds::attrs::name_t>("hhds::attrs::name");
    hhds::register_attr_tag<lnast_attrs::lnast_name_t>("lnast_attrs::lnast_name");
    hhds::register_attr_tag<lnast_attrs::simulation_init_t>("lnast_attrs::simulation_init");
    // hhds::attrs::srcid self-registers (srcid.hpp), so no entry here.
  }
};
[[maybe_unused]] const Lnast_attr_init lnast_attr_init_{};
}  // namespace

void Lnast_node::dump() const { std::print("{}, {}\n", Lnast_ntype::debug_name(get_type()), get_name()); }

const std::shared_ptr<Lnast_name_pool>& Lnast::active_name_pool() {
  // One pool per thread. A module compile is single-threaded (the upass O(N)
  // invariant), so every Lnast it builds — the unit, its staging rebuilds,
  // scratch inline bodies, specialization clones, and any sibling unit pulled
  // in by import resolution — shares this pool with no locks. Name ids are
  // pool-relative and get_name resolves via the Lnast object's pool, so this
  // shared pool is what keeps a cross-unit `lnastA->get_name(nidB)` correct.
  // A separately-spawned parallel module thread gets its own pool; each Lnast
  // captures its thread's pool by shared_ptr at construction, so a unit built
  // on another thread still resolves through its own.
  static thread_local std::shared_ptr<Lnast_name_pool> pool = std::make_shared<Lnast_name_pool>();
  return pool;
}

Lnast::Lnast(std::string_view _module_name) : forest_(hhds::Forest::create()), top_module_name(_module_name) {
  // Each Lnast owns one tree body in its private forest. The TreeIO carries
  // the module name; the Tree body is created lazily here so that
  // get_root() works only after set_root() has stamped the top node.
  treeio_ = forest_->create_io(top_module_name);
  // Take the writable handle only to transition the slot to Public, then
  // hold the raw shared_ptr via get_tree(). Holding the writable handle
  // long-term keeps the slot in SlotState::Writing, which blocks
  // TreeIO::replace() and find_tree*/find_tree_rw queries.
  {
    auto writable = treeio_->create_tree();
  }
  tree_ = treeio_->get_tree();
}

Lnast::Lnast(std::shared_ptr<hhds::Tree> body, std::string_view _module_name) : tree_(std::move(body)), top_module_name(_module_name) {
  // Tree-only wrapper: no Forest, no TreeIO. replace_body() will assert.
  if (tree_ && !top_module_name.empty()) {
    tree_->set_name(top_module_name);
  }
}

Lnast::~Lnast() = default;

void Lnast::replace_body(std::shared_ptr<hhds::Tree> new_body) {
  I(treeio_, "replace_body: this Lnast was not constructed with a TreeIO");
  const auto simulation_init = get_simulation_init();
  // Drop our raw ref so the body's only owner is the slot (otherwise
  // replace's keep_previous default-false path would still see refs).
  tree_.reset();
  treeio_->replace(std::move(new_body));
  tree_ = treeio_->get_tree();
  if (!simulation_init.empty()) {
    set_simulation_init(simulation_init);
  }
  // Node class-indices are body-relative: a swapped-in body invalidates any
  // recorded dead-statement marks (the Lnast overload below re-transfers the
  // staging's own marks after this).
  dce_dead_stmts_.clear();
  tolg_scan_cache_ = {};
  lowering_tree_.reset();  // built against the body just replaced
  lowering_dead_stmts_.clear();
}

void Lnast::set_lowering_body(Lnast& lowering) {
  I(lowering.name_pool_ == name_pool_, "set_lowering_body: the copy must share this Lnast's name pool");
  lowering_tree_ = lowering.tree_ptr();
  lowering_dead_stmts_ = std::move(lowering.dce_dead_stmts_);
  // The root carries the unit's simulation program; the copy predates the
  // body swap that re-attached it to this body's root.
  if (const auto init = get_simulation_init(); !init.empty()) {
    lowering_tree_->get_root_node().attr(lnast_attrs::simulation_init).set(init);
  }
}

Lnast::Lowering_scope::Lowering_scope(Lnast& ln) : ln_(&ln) {
  if (ln.lowering_tree_ == nullptr) {
    return;
  }
  active_ = true;
  saved_scan_ = ln.tolg_scan_cache_;
  std::swap(ln.tree_, ln.lowering_tree_);
  std::swap(ln.dce_dead_stmts_, ln.lowering_dead_stmts_);
  ln.tolg_scan_cache_ = {};  // nothing memoized off the private body outlives the scope
}

Lnast::Lowering_scope::~Lowering_scope() {
  if (!active_) {
    return;
  }
  std::swap(ln_->tree_, ln_->lowering_tree_);
  std::swap(ln_->dce_dead_stmts_, ln_->lowering_dead_stmts_);
  ln_->tolg_scan_cache_ = *saved_scan_;
}

void Lnast::replace_body(const std::shared_ptr<Lnast>& staging) {
  I(staging, "replace_body: null staging Lnast");
  // Adopt the pool the staging interned its names into FIRST: the body about to
  // be installed carries int32 name ids relative to staging->name_pool_, so the
  // pool must travel with the tree or get_name would resolve against this
  // Lnast's stale pool.
  name_pool_ = staging->name_pool_;
  replace_body(staging->tree_ptr());
  // DCE mark-only mode: the dead-statement marks were computed against the
  // staging body just installed — they ride along for tolg to skip.
  dce_dead_stmts_ = std::move(staging->dce_dead_stmts_);
}

void Lnast::export_into(hhds::Forest& forest, std::string_view storage_name) const {
  if (storage_name.empty()) {
    storage_name = top_module_name;
  }
  auto tio = forest.find_io(storage_name);
  if (!tio) {
    tio = forest.create_io(storage_name);
    // Materialize the slot so it is Public and replace() below can swap it.
    auto writable = tio->create_tree();
  }
  // clone() deep-copies the body INCLUDING the flat-storage attribute stores
  // (srcid), so the exported unit is a faithful copy.
  auto body = tree_->clone();
  // Names live in memory as interner-relative int32 ids (lnast_name) that are
  // meaningless once this Lnast's pool is gone. Materialize them as resolved
  // std::string hhds::attrs::name on the clone (the on-disk `ln:` format and
  // what LGraph consumers expect) and drop the int ids. The live tree keeps the
  // ints. Attr-store mutation does not move tree nodes, so the pre-order walk is
  // safe to mutate during.
  for (auto nid : body->body().nodes(hhds::Tree_order::preorder)) {
    auto ref = nid.attr(lnast_attrs::lnast_name);
    const auto id = ref.get_or(int32_t{0});
    if (id == 0) {
      continue;
    }
    const auto sv = name_pool_->resolve(id);
    if (!sv.empty()) {
      nid.attr(hhds::attrs::name).set(std::string(sv));
    }
    ref.del();
  }
  // Union this unit's locator into the forest-level table (Forest::save only
  // writes it — the tree-side union is the exporter's job) and rewrite the
  // clone's srcid values through the remap. Matching spans re-mint to the same
  // id, so the remap is empty except on a true hash collision.
  if (!srcloc_.empty()) {
    const auto remap = forest.source_map().merge(srcloc_);
    if (!remap.empty() && body->has_attr(hhds::attrs::srcid)) {
      auto& ids = body->attr_store(hhds::attrs::srcid);
      for (auto& [key, value] : ids) {
        if (const auto it = remap.find(value); it != remap.end()) {
          value = it->second;
        }
      }
    }
  }
  tio->replace(std::move(body));
}

std::shared_ptr<Lnast> Lnast::adopt(std::shared_ptr<hhds::Forest> forest, std::string_view module_name, std::string_view storage_name) {
  if (!forest) {
    return nullptr;
  }
  auto tio = forest->find_io(storage_name.empty() ? module_name : storage_name);
  if (!tio) {
    return nullptr;
  }
  auto lnast = std::make_shared<Lnast>(module_name);
  lnast->forest_ = std::move(forest);
  lnast->treeio_ = std::move(tio);
  lnast->tree_ = lnast->treeio_->get_tree();
  lnast->top_module_name = std::string{module_name};
  // The on-disk body carries names as std::string hhds::attrs::name (see
  // export_into). Re-intern them into this Lnast's pool as int32 lnast_name and
  // drop the strings, so the in-memory representation matches a freshly-built
  // Lnast (int ids, lean per-node storage).
  if (lnast->tree_) {
    for (auto nid : lnast->tree_->body().nodes(hhds::Tree_order::preorder)) {
      auto ref = nid.attr(hhds::attrs::name);
      const auto* p = ref.try_get();
      if (p == nullptr || p->empty()) {
        continue;
      }
      lnast->set_name(nid, *p);  // interns -> sets lnast_name
      ref.del();
    }
  }
  // Loaded srcids live in the Forest's table (srcmap.txt); chain to it as a
  // read-only base so span_of resolves them. forest_ is co-owned, so the base
  // outlives this Lnast.
  lnast->srcloc_.set_base(&lnast->forest_->source_map());
  return lnast;
}

// ─────────────────────────────────────────────────────────────────────────
// Mutation
// ─────────────────────────────────────────────────────────────────────────

Lnast_nid Lnast::set_root(Lnast_ntype::Lnast_ntype_int type) {
  auto root = tree_->add_root_node();
  set_data(root, type);
  return root;
}

Lnast_nid Lnast::copy_node(const Lnast_nid& src, Lnast& dst, const Lnast_nid& parent) const {
  const auto type = get_type(src);
  const auto copy = dst.add_child(parent, type);
  if (Lnast_ntype::is_ref(type) || Lnast_ntype::is_const(type)) {
    dst.set_name_id(copy, name_pool_ == dst.name_pool_ ? get_name_id(src) : dst.intern_name(get_name(src)));
  }
  if (srcid_carries(type)) {
    dst.set_srcid(copy, dst.source_locator().import_from(source_locator(), get_srcid(src)));
  }
  return copy;
}

void Lnast::copy_subtree(const Lnast_nid& src, Lnast& dst, const Lnast_nid& parent) const {
  const auto copy = copy_node(src, dst, parent);
  for (auto child : children(src)) {
    copy_subtree(child, dst, copy);
  }
}

Lnast_nid Lnast::add_child(const Lnast_nid& parent, Lnast_ntype::Lnast_ntype_int type) {
  auto child = parent.add_child();
  set_data(child, type);
  return child;
}

Lnast_nid Lnast::add_child(const Lnast_nid& parent, const Lnast_node& n) {
  auto child = parent.add_child();
  set_data(child, n);
  return child;
}

Lnast_nid Lnast::get_port_type(const Lnast_nid& port) const {
  auto c = get_first_child(port);  // name, then the default
  if (!c.is_invalid()) {
    c = get_sibling_next(c);
  }
  while (!c.is_invalid()) {
    c = get_sibling_next(c);
    if (c.is_invalid() || !(Lnast_ntype::is_stages(get_type(c)) || Lnast_ntype::is_attr_set(get_type(c)))) {
      break;
    }
  }
  return c;
}

std::string_view Lnast::get_port_attr(const Lnast_nid& port, std::string_view key) const {
  for (auto c = get_first_child(port); !c.is_invalid(); c = get_sibling_next(c)) {
    if (!Lnast_ntype::is_attr_set(get_type(c))) {
      continue;
    }
    const auto name = get_first_child(c);
    const auto key_n = name.is_invalid() ? name : get_sibling_next(name);
    const auto value = key_n.is_invalid() ? key_n : get_sibling_next(key_n);
    if (!value.is_invalid() && get_name(key_n) == key) {
      return get_name(value);
    }
  }
  return {};
}

Lnast_nid Lnast::add_port_attr(const Lnast_nid& port, std::string_view name, std::string_view key, std::string_view value) {
  const auto a = add_child(port, Lnast_ntype::create_attr_set());
  add_child(a, Lnast_node::create_ref(name));
  add_child(a, Lnast_node::create_const(key));
  add_child(a, Lnast_node::create_const(value));
  return a;
}

// ─────────────────────────────────────────────────────────────────────────
// Payload accessors. The Lnast_ntype enum lives in the native HHDS Type
// slot (uint16_t). Token/text/fname ride on flat-storage attributes.
// ─────────────────────────────────────────────────────────────────────────

Lnast_ntype::Lnast_ntype_int Lnast::get_type(const Lnast_nid& nid) const { return static_cast<Lnast_ntype::Lnast_ntype_int>(nid.get_type()); }

void Lnast::set_type(const Lnast_nid& nid, Lnast_ntype::Lnast_ntype_int t) { nid.set_type(static_cast<hhds::Type>(t)); }

void Lnast::record_inline_site(const std::string& tag, const Lnast& callee, const std::string& site) {
  inline_sites_.insert_or_assign(tag, site);
  // Previously elaborated callees may already contain renamed locals.
  if (&callee != this) {
    for (const auto& [inner, chain] : callee.inline_sites_) {
      inline_sites_.insert_or_assign(tag + inner, site + " -> " + chain);
    }
  }
}

void Lnast::record_carry_seed(const std::string& name, std::string seed) { carry_seeds_.insert_or_assign(name, std::move(seed)); }

std::string Lnast::diagnostic_name(std::string_view name) const {
  // Strip only prefixes for which this unit has a recorded call site. Users
  // may legitimately have a signal named inl1_counter.
  std::string_view local = name;
  std::string trace;
  size_t offset = 0;
  while (name.substr(offset).starts_with("inl")) {
    const auto end = name.find('_', offset);
    if (end == std::string_view::npos) {
      break;
    }
    offset = end + 1;
    const auto it = inline_sites_.find(name.substr(0, offset));
    if (it == inline_sites_.end()) {
      break;
    }
    local = name.substr(offset);
    trace = it->second;
  }
  std::string result(local);
  if (!trace.empty()) {
    result += " (inlined through " + trace + ")";
  }
  if (const auto seed = carry_seeds_.find(name); seed != carry_seeds_.end()) {
    result += " (loop initializer: " + seed->second + ")";
  }
  return result;
}

std::string_view Lnast::get_name(const Lnast_nid& nid) const {
  // lnast_name uses HHDS dense_layout: the authoritative attribute is a direct
  // vector lookup, while the interned id keeps each node payload to int32_t.
  const auto id = nid.attr(lnast_attrs::lnast_name).get_or(int32_t{0});
  return id == 0 ? std::string_view{} : name_pool_->resolve(id);
}

int32_t Lnast::get_name_id(const Lnast_nid& nid) const { return nid.attr(lnast_attrs::lnast_name).get_or(int32_t{0}); }

const Dlop& Lnast::get_const_value(std::string_view const_text) const {
  // The parse memo lives in hlop (Dlop::from_pyrope_cached) so EVERY Dlop client
  // shares one cache, not just LNAST. The cost being dodged is from_pyrope ->
  // init_from_pyrope -> Blop::shln (per-digit), which re-ran on every operand/
  // pass access of the same constant. Throws like from_pyrope on a malformed
  // literal (callers handle non-numeric text as they did around from_pyrope).
  return Dlop::from_pyrope_cached(const_text);
}

void Lnast::set_name(const Lnast_nid& nid, std::string_view name) {
  if (name.empty()) {
    auto ref = nid.attr(lnast_attrs::lnast_name);
    if (ref.has()) {
      ref.del();
    }
    return;
  }
  nid.attr(lnast_attrs::lnast_name).set(name_pool_->intern(name));
}

void Lnast::set_name_id(const Lnast_nid& nid, int32_t id) {
  auto ref = nid.attr(lnast_attrs::lnast_name);
  if (id == 0) {
    if (ref.has()) {
      ref.del();
    }
    return;
  }
  ref.set(id);
}

void Lnast::rehome_name_pool(const std::shared_ptr<Lnast_name_pool>& pool) {
  I(pool, "rehome_name_pool: null target pool");
  // Parser-streamed lambda siblings are built on the same worker thread and
  // therefore share this wrapper's old pool. Rehome the whole transient unit
  // family before publishing it to the single-threaded compile closure.
  for (auto& child : streamed_lambda_lnasts_) {
    if (child) {
      child->rehome_name_pool(pool);
    }
  }
  if (pool == name_pool_) {
    return;
  }

  absl::flat_hash_map<int32_t, int32_t> remap;
  for (auto nid : tree_->body().nodes(hhds::Tree_order::preorder)) {
    auto ref = nid.attr(lnast_attrs::lnast_name);
    const auto old = ref.get_or(int32_t{0});
    if (old == 0) {
      continue;
    }
    auto [it, inserted] = remap.try_emplace(old, 0);
    if (inserted) {
      it->second = pool->intern(name_pool_->resolve(old));
    }
    ref.set(it->second);
  }
  name_pool_ = pool;
}

uint32_t Lnast::tmp_site_hash(const Lnast_nid& ref_nid, const absl::flat_hash_map<std::string, std::string>* remap) const {
  namespace hu = livehd::hash_util;

  uint64_t h = hu::kFnv1a64_offset;
  auto mix = [&h](std::string_view s) {
    h = hu::fnv1a64(s, h);
    h ^= 0xffu;  // field separator so ("ab","c") and ("a","bc") differ
    h *= hu::kFnv1a64_prime;
  };

  const auto parent = get_parent(ref_nid);
  if (parent.is_invalid()) {
    mix(get_name(ref_nid));
  } else {
    // The type name (not the enum value) so the hash survives ntype-table
    // reorderings; leaf kinds are tagged so ref 'x' and const 'x' differ.
    mix(Lnast_ntype::debug_name(get_type(parent)));
    for (const auto& c : children(parent)) {
      if (c == ref_nid) {
        continue;
      }
      const auto t = get_type(c);
      if (Lnast_ntype::is_ref(t) || Lnast_ntype::is_const(t)) {
        std::string_view txt = get_name(c);
        if (remap != nullptr) {
          const auto it = remap->find(txt);
          if (it != remap->end()) {
            txt = it->second;
          }
        }
        mix(Lnast_ntype::is_ref(t) ? "r" : "c");
        mix(txt);
      } else {
        mix("n");
        mix(Lnast_ntype::debug_name(t));
      }
    }
  }
  return static_cast<uint32_t>(h ^ (h >> 32));
}

hhds::SourceId Lnast::get_srcid(const Lnast_nid& nid) const {
  return nid.attr(hhds::attrs::srcid).get_or(hhds::SourceId_invalid);  // single lookup
}

void Lnast::set_srcid(const Lnast_nid& nid, hhds::SourceId id) {
  if (id == hhds::SourceId_invalid) {
    return;
  }
  nid.attr(hhds::attrs::srcid).set(id);
}

livehd::diag::Span Lnast::span_of(const Lnast_nid& nid) const {
  if (nid.is_invalid()) {
    return {};
  }
  return srcloc_.resolve_span(get_srcid(nid));
}

livehd::diag::Span Lnast::span_of_nearest(const Lnast_nid& nid) const {
  // Walk the ancestor chain (the node itself first) until one resolves a span.
  // get_parent of the root is invalid, which terminates the loop.
  for (auto n = nid; !n.is_invalid(); n = get_parent(n)) {
    auto sp = span_of(n);
    if (!sp.is_null()) {
      return sp;
    }
  }
  return {};
}

std::vector<livehd::diag::Note> Lnast::notes_of(const Lnast_nid& nid, std::string_view message) const {
  if (nid.is_invalid()) {
    return {};
  }
  return livehd::diag::notes_from(srcloc_.resolve_spans(get_srcid(nid)), message);
}

void Lnast::set_data(const Lnast_nid& nid, Lnast_ntype::Lnast_ntype_int type) {
  set_type(nid, type);
  set_name(nid, {});
  if (pending_srcid_ != hhds::SourceId_invalid && srcid_carries(type)) {
    set_srcid(nid, pending_srcid_);
  }
}

void Lnast::set_data(const Lnast_nid& nid, const Lnast_node& n) {
  set_type(nid, n.get_type());
  set_name(nid, n.get_name());
  if (pending_srcid_ != hhds::SourceId_invalid && srcid_carries(n.get_type())) {
    set_srcid(nid, pending_srcid_);
  }
}

// ─────────────────────────────────────────────────────────────────────────
// print / dump
//
// hhds split: print() is pretty-only (box-drawing, not round-trippable);
// dump() goes through write_dump and is round-trippable by hhds
// Tree::read_dump (with lnast_type_table()); the lnast-side attributes
// (name, src) ride in the dump as `'<name>' @(loc=..,fname=..)`.
// ─────────────────────────────────────────────────────────────────────────

namespace {

// Build a Type_entry table indexed by Lnast_ntype enum value. The Type
// stored on each tree node is Lnast_ntype's uint8_t, so type_table[i].name
// must equal Lnast_ntype::to_sv(i) for read_dump to round-trip.
std::span<const hhds::Type_entry> lnast_type_table() {
  static const auto table = []() {
    std::vector<hhds::Type_entry> t;
    t.reserve(Lnast_ntype::Lnast_ntype_last_invalid);
    for (uint8_t i = 0; i < Lnast_ntype::Lnast_ntype_last_invalid; ++i) {
      t.push_back({Lnast_ntype::to_sv(static_cast<Lnast_ntype::Lnast_ntype_int>(i)), hhds::Statement_class::Node});
    }
    return t;
  }();
  return table;
}

}  // namespace

void Lnast::print(std::ostream& os, const Lnast_nid& root_nid) const {
  hhds::Tree::PrintOptions opts;
  opts.show_types = false;
  opts.node_text = [this](const hhds::Tree::Node_class& node) {
    const auto t = get_type(node);
    const auto n = get_name(node);
    return std::format("{}: {}", Lnast_ntype::to_sv(t), n);
  };
  opts.attributes.emplace_back("loc", [this](const hhds::Tree::Node_class& node) -> std::optional<std::string> {
    const auto span = span_of(node);
    if (span.is_null()) {
      return std::nullopt;
    }
    return std::format("{}-{}@{}", span.start_byte.value_or(0), span.end_byte.value_or(0), span.file);
  });
  tree_->print(os, root_nid, opts);
}

void Lnast::dump(std::ostream& os) const {
  hhds::Tree::PrintOptions opts;
  opts.type_table = lnast_type_table();
  opts.show_types = true;
  // node_text is just the variable name (the type column already carries
  // the lnast type). hhds write_dump suppresses node_text only when it
  // equals the type name, so we echo the type name back for unnamed nodes
  // — that prints as bare "assign" instead of "assign ''".
  opts.node_text = [this](const hhds::Tree::Node_class& node) -> std::string {
    auto n = get_name(node);
    if (n.empty()) {
      return std::string(Lnast_ntype::to_sv(get_type(node)));
    }
    return std::string(n);
  };
  opts.attributes.emplace_back("src", [this](const hhds::Tree::Node_class& node) -> std::optional<std::string> {
    const auto id = get_srcid(node);
    if (id == hhds::SourceId_invalid) {
      return std::nullopt;
    }
    return std::to_string(id);
  });
  tree_->write_dump(os, opts);
}

void Lnast::dump(const std::string& filename) const {
  std::ofstream ofs(filename);
  if (!ofs.is_open()) {
    // iassert's I() has no formatted 3-arg form; report like every other
    // recoverable error path (a std::runtime_error the caller classifies).
    throw std::runtime_error(std::format("lnast.dump: cannot open {} for writing", filename));
  }
  dump(ofs);
}

// The import bindings of `ln`'s top-level statements, binding -> unit text: an
// `import` call's destination (`func_call(Cnt, 'import', 'lib.ent')`) and a
// copy of one (`store(lib, %t)`). Before upass folds them, a call names its
// callee through such a binding (`Cnt(...)`, `lib.ent(...)`).
absl::flat_hash_map<std::string, std::string> Lnast::top_level_import_bindings() const {
  absl::flat_hash_map<std::string, std::string> out;
  for (auto top : children(get_root())) {
    if (!Lnast_ntype::is_stmts(get_type(top))) {
      continue;
    }
    for (auto stmt : children(top)) {
      const auto dst = get_first_child(stmt);
      const auto arg = dst.is_invalid() ? dst : get_sibling_next(dst);
      if (arg.is_invalid() || !Lnast_ntype::is_ref(get_type(dst))) {
        continue;
      }
      if (Lnast_ntype::is_func_call(get_type(stmt))) {
        const auto txt = get_sibling_next(arg);
        if (Lnast_ntype::is_const(get_type(arg)) && get_name(arg) == "import" && !txt.is_invalid()) {
          std::string_view t = get_name(txt);
          if (t.size() >= 2 && (t.front() == '\'' || t.front() == '"') && t.back() == t.front()) {
            t = t.substr(1, t.size() - 2);
          }
          out.insert_or_assign(std::string(get_name(dst)), std::string(t));
        }
      } else if (Lnast_ntype::is_store(get_type(stmt)) && Lnast_ntype::is_ref(get_type(arg)) && get_sibling_next(arg).is_invalid()) {
        if (const auto it = out.find(get_name(arg)); it != out.end()) {
          auto text = it->second;
          out.insert_or_assign(std::string(get_name(dst)), std::move(text));
        }
      }
    }
  }
  return out;
}

namespace {
// The kind of a `cassert` node, a constant behind its operand (none: an `assert`).
std::string_view cassert_kind(const Lnast& ln, const Lnast_nid& nid) {
  const auto cond = ln.get_first_child(nid);
  const auto kind = cond.is_invalid() ? cond : ln.get_sibling_next(cond);
  return kind.is_invalid() || !Lnast_ntype::is_const(ln.get_type(kind)) ? std::string_view{} : ln.get_name(kind);
}
}  // namespace

bool Lnast::is_assertion(const Lnast_nid& nid) const {
  if (!Lnast_ntype::is_cassert(get_type(nid))) {
    return false;
  }
  const auto kind = cassert_kind(*this, nid);
  return kind != "__fkind__cassert" && kind != "__fkind__assume_nocheck" && kind != "__fkind__undefined" && kind != "__fkind__commit";
}

bool Lnast::is_commit_marker(const Lnast_nid& nid) const { return Lnast_ntype::is_cassert(get_type(nid)) && cassert_kind(*this, nid) == "__fkind__commit"; }
