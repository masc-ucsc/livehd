// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "program_order.hpp"

#include <algorithm>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/strings/str_cat.h"
#include "diag.hpp"

namespace upass {
namespace {

using N = Lnast_ntype;
using Name_set = absl::flat_hash_set<std::string>;

std::string_view unquote(std::string_view s) {
  while (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) {
    s = s.substr(1, s.size() - 2);
  }
  return s;
}

// `t` covers `t.a`.
bool covers(std::string_view a, std::string_view b) { return b.starts_with(a) && (a.size() == b.size() || b[a.size()] == '.'); }
bool overlap(std::string_view a, std::string_view b) { return covers(a, b) || covers(b, a); }

bool touches(const Name_set& written, std::string_view path) {
  return std::ranges::any_of(written, [&](const auto& w) { return overlap(w, path); });
}

bool is_field(std::string_view key) { return !key.empty() && (key.front() < '0' || key.front() > '9') && key.front() != '-' && key.front() != '['; }

// The register state an access names: `t.q.a` for `t` and the levels q, a.
struct Access {
  std::string path;
  bool indexed = false;  // followed by an entry index: `path` is a memory
};

struct Reg {
  Lnast_nid type;
  std::vector<Lnast_nid> specs;  // an inline tuple type: type_spec(reg.field, ..), attr_set(reg.field, typename, ..)
  Lnast_nid shape;               // ... and its field list, tuple_add(%t, a, b) stored to the register
  Lnast_nid last;                // the last statement of the declaration
};

class Program_order {
public:
  Program_order(const std::shared_ptr<Lnast>& ln, const std::vector<std::shared_ptr<Lnast>>* units) : ln_(ln), units_(units) {}

  void run() {
    const auto body = body_of(*ln_);
    if (body.is_invalid()) {
      return;
    }
    collect(body);
    if (regs_.empty()) {
      return;
    }
    Name_set written;
    walk(body, written);
    if (needed_.empty()) {
      return;
    }
    plan();
    report();
    rebuild();
  }

  // Whether a callee that takes `formal` by reference reads it after writing
  // it, so the caller must hand it a variable and not the register.
  static bool formal_needs_companion(const std::shared_ptr<Lnast>& callee, std::string_view formal, const std::vector<std::shared_ptr<Lnast>>* units) {
    const auto body = body_of(*callee);
    if (body.is_invalid()) {
      return false;
    }
    Program_order po(callee, units);
    po.regs_.try_emplace(std::string(formal));
    Name_set written;
    po.walk(body, written);
    return !po.needed_.empty();
  }

private:
  static Lnast_nid body_of(const Lnast& ln) {
    bool io = false;
    Lnast_nid body;
    for (auto c : ln.children(ln.get_root())) {
      io = io || N::is_io(ln.get_type(c));
      if (N::is_stmts(ln.get_type(c))) {
        body = c;
      }
    }
    return io ? body : Lnast_nid{};
  }

  [[nodiscard]] bool is_ref(const Lnast_nid& n) const { return !n.is_invalid() && N::is_ref(ln_->get_type(n)); }
  [[nodiscard]] bool is_const(const Lnast_nid& n) const { return !n.is_invalid() && N::is_const(ln_->get_type(n)); }

  // The declared register a path belongs to, or "".
  [[nodiscard]] std::string_view reg_of(std::string_view path) const {
    for (auto p = path;; p = p.substr(0, p.rfind('.'))) {
      if (const auto it = regs_.find(p); it != regs_.end()) {
        return it->first;
      }
      if (p.find('.') == std::string_view::npos) {
        return {};
      }
    }
  }

  // The access of `base` and the field levels after it, up to `end`.
  [[nodiscard]] Access access(const Lnast_nid& base, const Lnast_nid& end = {}) const {
    Access a{.path = std::string(ln_->get_name(base))};
    for (auto k = ln_->get_sibling_next(base); !k.is_invalid() && k != end; k = ln_->get_sibling_next(k)) {
      if (!is_const(k) || !is_field(unquote(ln_->get_name(k)))) {
        a.indexed = true;
        break;
      }
      absl::StrAppend(&a.path, ".", unquote(ln_->get_name(k)));
    }
    return a;
  }

  [[nodiscard]] Lnast_nid last_child(const Lnast_nid& n) const {
    Lnast_nid l;
    for (auto c : ln_->children(n)) {
      l = c;
    }
    return l;
  }

  // The registers whose reads follow program order here. A memory resolves its
  // ordering in tolg, a `stage` register is a delay, a latch is transparent.
  void collect(const Lnast_nid& body) {
    Name_set old_order;
    for (const auto& n : ln_->depth_preorder(body)) {
      const auto t = ln_->get_type(n);
      const auto c0 = ln_->get_first_child(n);
      const auto c1 = c0.is_invalid() ? c0 : ln_->get_sibling_next(c0);
      if (!is_ref(c0) || c1.is_invalid()) {
        continue;
      }
      const auto name = ln_->get_name(c0);
      const auto c2 = ln_->get_sibling_next(c1);
      if (N::is_attr_set(t) && is_const(c1) && ln_->get_name(c1) == "ordering" && !c2.is_invalid() && unquote(ln_->get_name(c2)) != "program") {
        old_order.emplace(name);  // tolg rejects the values a register does not take
      }
      if (!N::is_declare(t) || !is_const(c2) || ln_->get_name(c2) != "reg" || N::is_comp_type_array(ln_->get_type(c1)) || Lnast::is_tmp(name)
          || name.starts_with("___")) {  // `___`: a compiler-made register (the fluid desugar), written for flop reads
        continue;
      }
      bool stage = false;
      for (auto c = ln_->get_sibling_next(c2); !c.is_invalid(); c = ln_->get_sibling_next(c)) {
        stage = stage || N::is_stages(ln_->get_type(c));
      }
      if (!stage) {
        regs_[std::string(name)] = Reg{.type = c1, .specs = {}, .shape = {}, .last = n};
      }
    }
    for (const auto& o : old_order) {
      absl::erase_if(regs_, [&](const auto& kv) { return covers(o, kv.first); });
    }
    for (auto& [name, r] : regs_) {
      declaration_tail(name, r);
    }
  }

  // The statements that complete a declaration: its attributes, the field types
  // of an inline tuple type, and the field list stored to it (not a write).
  void declaration_tail(std::string_view name, Reg& r) {
    for (auto s = ln_->get_sibling_next(r.last); !s.is_invalid(); s = ln_->get_sibling_next(s)) {
      const auto t = ln_->get_type(s);
      const auto c0 = ln_->get_first_child(s);
      if (!is_ref(c0)) {
        return;
      }
      if ((N::is_type_spec(t) || N::is_attr_set(t)) && covers(name, ln_->get_name(c0))) {
        const auto key = ln_->get_sibling_next(c0);
        if (N::is_attr_set(t) && ln_->get_name(key) == "valid") {
          return;
        }
        if (N::is_type_spec(t) || ln_->get_name(key) == "typename") {
          r.specs.push_back(s);
        }
        r.last = s;
        continue;
      }
      if (!N::is_tuple_add(t) || r.specs.empty()) {
        return;
      }
      for (auto f = ln_->get_sibling_next(c0); !f.is_invalid(); f = ln_->get_sibling_next(f)) {
        if (!is_ref(f)) {
          return;  // a value
        }
      }
      const auto st = ln_->get_sibling_next(s);
      const auto dst = st.is_invalid() || !N::is_store(ln_->get_type(st)) ? Lnast_nid{} : ln_->get_first_child(st);
      const auto src = dst.is_invalid() ? dst : ln_->get_sibling_next(dst);
      if (is_ref(dst) && is_ref(src) && ln_->get_name(dst) == name && ln_->get_name(src) == ln_->get_name(c0)) {
        r.shape = s;
        r.last = st;
        shape_.insert(s);
        shape_.insert(st);
      }
      return;
    }
  }

  // ── types ──────────────────────────────────────────────────────────────

  struct Type {
    const Lnast* ln = nullptr;
    Lnast_nid nid;
  };

  // The declarations of every named type: `P` (an alias) and `P.a` (a field).
  // Read only for a tuple register that needs a companion.
  void load_types() {
    if (types_loaded_ || units_ == nullptr) {
      return;
    }
    types_loaded_ = true;
    const auto own = ln_->get_top_module_name();
    for (const auto& u : *units_) {
      if (!u || !body_of(*u).is_invalid()) {
        continue;  // a lambda body: its types come from its file
      }
      const bool mine = own.starts_with(u->get_top_module_name());
      for (const auto& n : u->depth_preorder(u->get_root())) {
        const auto t = u->get_type(n);
        if (!N::is_type_spec(t) && !N::is_declare(t)) {
          continue;
        }
        const auto c0 = u->get_first_child(n);
        const auto c1 = c0.is_invalid() ? c0 : u->get_sibling_next(c0);
        if (c1.is_invalid() || !N::is_ref(u->get_type(c0)) || N::is_prim_type_none(u->get_type(c1))) {
          continue;
        }
        const Type ty{u.get(), c1};
        const auto [it, fresh] = types_.try_emplace(std::string(u->get_name(c0)), ty);
        if (!fresh && mine) {
          it->second = ty;  // the caller's own file wins
        }
      }
    }
  }

  static std::string_view plain_type(std::string_view name) { return name.substr(name.rfind('.') + 1); }

  // The type of a register path, or {} when it is not known here.
  [[nodiscard]] Type type_of(std::string_view path) {
    const auto reg = reg_of(path);
    Type ty{ln_.get(), regs_.at(reg).type};
    std::string_view rest = path.substr(reg.size());
    if (!rest.empty() && N::is_prim_type_none(ln_->get_type(ty.nid))) {  // an inline tuple type
      Type spec;
      size_t len = 0;
      for (const auto& sp : regs_.at(reg).specs) {
        const auto c0 = ln_->get_first_child(sp);
        const auto nm = ln_->get_name(c0);
        if (N::is_type_spec(ln_->get_type(sp)) && covers(nm, path) && nm.size() > len) {
          spec = Type{ln_.get(), ln_->get_sibling_next(c0)};
          len = nm.size();
        }
      }
      if (len == 0) {
        return {};
      }
      ty = spec;
      rest = path.substr(len);
    }
    while (!rest.empty()) {
      rest = rest.substr(1);
      const auto fld = rest.substr(0, rest.find('.'));
      rest = rest.substr(fld.size());
      if (ty.nid.is_invalid() || !N::is_ref(ty.ln->get_type(ty.nid))) {
        return {};
      }
      load_types();
      const auto it = types_.find(absl::StrCat(plain_type(ty.ln->get_name(ty.nid)), ".", fld));
      if (it == types_.end()) {
        return {};
      }
      ty = it->second;
    }
    return ty;
  }

  [[nodiscard]] bool has_memory(const Type& ty, int depth = 0) {
    if (ty.nid.is_invalid() || depth > 16) {
      return false;
    }
    if (N::is_comp_type_array(ty.ln->get_type(ty.nid))) {
      return true;
    }
    if (!N::is_ref(ty.ln->get_type(ty.nid))) {
      return false;
    }
    load_types();
    const std::string name(plain_type(ty.ln->get_name(ty.nid)));
    if (const auto it = types_.find(name); it != types_.end() && it->second.nid != ty.nid && has_memory(it->second, depth + 1)) {
      return true;
    }
    const auto prefix = absl::StrCat(name, ".");
    return std::ranges::any_of(types_, [&](const auto& kv) { return kv.first.starts_with(prefix) && has_memory(kv.second, depth + 1); });
  }

  // A memory, or a tuple holding one: tolg orders its accesses.
  [[nodiscard]] bool memory(const std::string& path) {
    if (const auto it = memory_.find(path); it != memory_.end()) {
      return it->second;
    }
    bool m = !regs_.at(reg_of(path)).type.is_invalid() && has_memory(type_of(path));
    for (const auto& sp : regs_.at(reg_of(path)).specs) {
      const auto c0 = ln_->get_first_child(sp);
      m = m || (N::is_type_spec(ln_->get_type(sp)) && covers(path, ln_->get_name(c0)) && has_memory(Type{ln_.get(), ln_->get_sibling_next(c0)}));
    }
    memory_.emplace(path, m);
    return m;
  }

  // ── analysis ───────────────────────────────────────────────────────────

  void read(const Lnast_nid& base, const Access& a, const Name_set& written, bool needs = true) {
    if (a.indexed || reg_of(a.path).empty() || !touches(written, a.path) || memory(a.path)) {
      return;
    }
    reads_.emplace(base, a.path);
    if (needs) {
      needed_.insert(a.path);
    }
  }

  // Every ref under `n` is a read, except a tuple field label.
  void read_all(const Lnast_nid& n, const Name_set& written) {
    if (is_ref(n)) {
      read(n, Access{.path = std::string(ln_->get_name(n))}, written);
      return;
    }
    if (n.is_invalid()) {
      return;
    }
    for (auto c : ln_->children(n)) {
      if (N::is_store(ln_->get_type(c))) {
        for (auto v = ln_->get_sibling_next(ln_->get_first_child(c)); !v.is_invalid(); v = ln_->get_sibling_next(v)) {
          read_all(v, written);
        }
      } else {
        read_all(c, written);
      }
    }
  }

  void write(const Lnast_nid& stmt, const Access& a, Name_set& written) {
    if (!a.indexed && !reg_of(a.path).empty()) {
      written.insert(a.path);
      writes_.emplace(stmt, a.path);
    }
  }

  // `r#[..] = x` splices into the register's pending value: set_mask(%t, r, ..)
  // followed by store(r, %t). Its base is not a read of its own.
  [[nodiscard]] bool is_partial_write(const Lnast_nid& set_mask, const Lnast_nid& dst, const Lnast_nid& base) const {
    int budget = 4;
    for (auto s = ln_->get_sibling_next(set_mask); !s.is_invalid() && budget > 0; s = ln_->get_sibling_next(s), --budget) {
      const auto lhs = ln_->get_first_child(s);
      if (N::is_store(ln_->get_type(s)) && is_ref(lhs) && ln_->get_name(lhs) == ln_->get_name(base)) {
        const auto rhs = ln_->get_sibling_next(lhs);
        return is_ref(rhs) && ln_->get_name(rhs) == ln_->get_name(dst);
      }
    }
    return false;
  }

  [[nodiscard]] std::shared_ptr<Lnast> callee_of(std::string_view name) const {
    std::shared_ptr<Lnast> hit;
    if (units_ == nullptr) {
      return hit;
    }
    const auto suffix = std::format(".{}", name);
    for (const auto& u : *units_) {
      if (!u) {
        continue;
      }
      const auto n = u->get_top_module_name();
      if (n == name) {
        return u;
      }
      if (n.ends_with(suffix)) {
        // The caller's own file wins over another file's lambda of the same name.
        const auto own = ln_->get_top_module_name();
        if (!hit || own.starts_with(n.substr(0, n.size() - suffix.size() + 1))) {
          hit = u;
        }
      }
    }
    return hit;
  }

  // The `ref` input an argument binds, or "" when it is passed by value.
  [[nodiscard]] std::string ref_formal(const std::shared_ptr<Lnast>& callee, std::string_view formal, int position) const {
    for (auto io : callee->children(callee->get_root())) {
      if (!N::is_io(callee->get_type(io))) {
        continue;
      }
      const auto inputs = callee->get_first_child(io);
      int i = 0;
      for (auto in : callee->children(inputs)) {
        const auto nm = callee->get_first_child(in);
        if (nm.is_invalid()) {
          continue;
        }
        const bool match = formal.empty() ? i == position : callee->get_name(nm) == formal;
        ++i;
        if (!match) {
          continue;
        }
        const auto mark = callee->get_sibling_next(nm);
        return !mark.is_invalid() && N::is_const(callee->get_type(mark)) && callee->get_name(mark) == "ref" ? std::string(callee->get_name(nm)) : std::string{};
      }
    }
    return {};
  }

  void call(const Lnast_nid& stmt, Name_set& written) {
    const auto dst = ln_->get_first_child(stmt);
    const auto callee = dst.is_invalid() ? dst : ln_->get_sibling_next(dst);
    if (callee.is_invalid()) {
      return;
    }
    const auto fname = ln_->get_name(callee);
    std::shared_ptr<Lnast> def;
    bool looked = false;
    int pos = 0;
    std::vector<Lnast_nid> refs;
    for (auto a = ln_->get_sibling_next(callee); !a.is_invalid(); a = ln_->get_sibling_next(a), ++pos) {
      std::string_view formal;
      Lnast_nid val = a;
      if (N::is_store(ln_->get_type(a))) {
        const auto f = ln_->get_first_child(a);
        formal = ln_->get_name(f);
        val = ln_->get_sibling_next(f);
      }
      if (formal == "type" && (fname == "wrap" || fname == "sat")) {
        continue;  // names the destination's type
      }
      if (!is_ref(val) || reg_of(ln_->get_name(val)).empty()) {
        read_all(val, written);
        continue;
      }
      if (!looked) {
        def = callee_of(fname);
        looked = true;
      }
      const Access arg{.path = std::string(ln_->get_name(val))};
      const bool self = formal == "__ref_arg" || formal == "__ufcs_arg";
      const auto by_ref = def ? ref_formal(def, self ? std::string_view{} : formal, pos) : std::string{};
      read(val, arg, written);
      if ((by_ref.empty() && formal != "__ref_arg") || memory(arg.path)) {
        continue;
      }
      // Passed by reference: the callee reads the current value and writes it.
      if (def && def != ln_ && !by_ref.empty() && depth_ < 8) {
        ++depth_;
        if (formal_needs_companion(def, by_ref, units_)) {
          needed_.insert(arg.path);
        }
        --depth_;
      }
      refs.push_back(val);
    }
    for (const auto& v : refs) {
      std::string name(ln_->get_name(v));
      ref_args_[stmt].push_back(v);
      ref_paths_.insert(name);
      written.insert(std::move(name));
    }
    if (is_ref(dst)) {
      write(stmt, Access{.path = std::string(ln_->get_name(dst))}, written);
    }
  }

  void collect_writes(const Lnast_nid& n, Name_set& out) const {
    for (auto c : ln_->children(n)) {
      const auto t = ln_->get_type(c);
      if (N::is_func_def(t)) {
        continue;
      }
      if (N::is_func_call(t)) {
        const auto callee = ln_->get_sibling_next(ln_->get_first_child(c));
        const auto def = callee.is_invalid() ? nullptr : callee_of(ln_->get_name(callee));
        int pos = 0;
        for (auto a = callee.is_invalid() ? callee : ln_->get_sibling_next(callee); !a.is_invalid(); a = ln_->get_sibling_next(a), ++pos) {
          if (!N::is_store(ln_->get_type(a))) {
            continue;
          }
          const auto f = ln_->get_first_child(a);
          const auto v = ln_->get_sibling_next(f);
          const auto form = ln_->get_name(f);
          const bool self = form == "__ref_arg" || form == "__ufcs_arg";
          if (is_ref(v) && !reg_of(ln_->get_name(v)).empty()
              && (form == "__ref_arg" || (def && !ref_formal(def, self ? std::string_view{} : form, pos).empty()))) {
            out.emplace(ln_->get_name(v));
          }
        }
      }
      const auto c0 = ln_->get_first_child(c);
      if (is_ref(c0) && !N::is_attr_get(t) && (N::is_store(t) || N::defines_first_child(t)) && !reg_of(ln_->get_name(c0)).empty()) {
        const auto a = N::is_store(t) ? access(c0, last_child(c)) : Access{.path = std::string(ln_->get_name(c0))};
        if (!a.indexed) {
          out.insert(a.path);
        }
      }
      collect_writes(c, out);
    }
  }

  void walk(const Lnast_nid& stmts, Name_set& written) {
    for (auto s : ln_->children(stmts)) {
      statement(s, written);
    }
  }

  void statement(const Lnast_nid& s, Name_set& written) {
    const auto t = ln_->get_type(s);
    const auto c0 = ln_->get_first_child(s);
    if (N::is_stmts(t)) {
      walk(s, written);
      return;
    }
    if (c0.is_invalid() || shape_.contains(s) || N::is_func_def(t) || N::is_type_spec(t) || N::is_delay_assign(t)) {
      return;  // a delayed read names the flop (or its input) explicitly
    }
    if (N::is_declare(t)) {
      if (is_ref(c0)) {
        const std::string name(ln_->get_name(c0));  // a register declared in a loop body starts over
        absl::erase_if(written, [&](const auto& w) { return covers(name, w); });
      }
      const auto type = ln_->get_sibling_next(c0);
      const auto mode = type.is_invalid() ? type : ln_->get_sibling_next(type);
      for (auto v = mode.is_invalid() ? mode : ln_->get_sibling_next(mode); !v.is_invalid(); v = ln_->get_sibling_next(v)) {
        read_all(v, written);
      }
      return;
    }
    if (N::is_if_like(t)) {
      const auto entry = written;
      for (auto c : ln_->children(s)) {
        if (N::is_stmts(ln_->get_type(c))) {
          auto arm = entry;
          walk(c, arm);
          written.insert(arm.begin(), arm.end());
        } else {
          read_all(c, entry);
        }
      }
      return;
    }
    if (N::is_for(t) || N::is_while(t) || N::is_tick(t) || N::is_rolled_for(t)) {
      collect_writes(s, written);  // a write of one iteration precedes every read of the next
      for (auto c : ln_->children(s)) {
        if (N::is_stmts(ln_->get_type(c))) {
          walk(c, written);
        } else if (c != c0 || N::is_while(t)) {
          read_all(c, written);
        }
      }
      return;
    }
    if (N::is_func_call(t)) {
      call(s, written);
      return;
    }
    const auto c1 = ln_->get_sibling_next(c0);
    if (N::is_attr_set(t)) {
      if (is_ref(c0) && is_const(c1) && ln_->get_name(c1) == "valid") {
        read_all(ln_->get_sibling_next(c1), written);
        write(s, Access{.path = std::string(ln_->get_name(c0))}, written);
      }
      return;  // a pin attribute names a signal, position independent
    }
    if (N::is_attr_get(t)) {
      const auto key = last_child(s);
      if (is_ref(c1) && is_const(key) && ln_->get_name(key) == "valid") {
        read(c1, access(c1, key), written);
      }
      return;
    }
    if (N::is_timecheck(t)) {
      read_all(c0, written);
      return;
    }
    if (N::is_tuple_get(t) && is_ref(c1)) {
      read(c1, access(c1), written);
      for (auto k = ln_->get_sibling_next(c1); !k.is_invalid(); k = ln_->get_sibling_next(k)) {
        read_all(k, written);
      }
      return;
    }
    const bool store = N::is_store(t);
    const bool has_dst = store || N::defines_first_child(t);
    if (N::is_set_mask(t) && is_ref(c1) && is_ref(c0)) {
      read(c1, Access{.path = std::string(ln_->get_name(c1))}, written, !is_partial_write(s, c0, c1));
      for (auto c = ln_->get_sibling_next(c1); !c.is_invalid(); c = ln_->get_sibling_next(c)) {
        read_all(c, written);
      }
    } else {
      for (auto c : ln_->children(s)) {
        if (has_dst && c == c0) {
          continue;
        }
        if (N::is_store(ln_->get_type(c))) {  // tuple field: label, value
          for (auto v = ln_->get_sibling_next(ln_->get_first_child(c)); !v.is_invalid(); v = ln_->get_sibling_next(v)) {
            read_all(v, written);
          }
        } else {
          read_all(c, written);
        }
      }
    }
    if (has_dst && is_ref(c0)) {
      write(s, store ? access(c0, last_child(s)) : Access{.path = std::string(ln_->get_name(c0))}, written);
    }
  }

  // `-d program-order`: every read that returns a value written this cycle.
  void report() const {
    if (!livehd::diag::enabled("upass.ssa", "program-order")) {
      return;
    }
    for (const auto& [n, path] : reads_) {
      if (needed_.contains(path)) {
        livehd::diag::info("upass.ssa", "program-order", "time")
            .msg("'{}': register `{}` is read after a write of the same cycle, so the read returns the written value", ln_->get_top_module_name(), path)
            .at(ln_->span_of_nearest(n))
            .emit();
      }
    }
  }

  // ── rewrite ────────────────────────────────────────────────────────────

  // One companion per needed path; an overlapping pair shares the shorter one,
  // and a register handed to a call by reference needs all of it.
  void plan() {
    Name_set lifted = needed_;
    for (const auto& p : needed_) {
      for (const auto& r : ref_paths_) {
        if (overlap(p, r)) {
          lifted.insert(covers(r, p) ? r : p);
        }
      }
    }
    for (const auto& p : needed_) {
      const std::string reg(reg_of(p));
      const auto& r = regs_.at(reg);
      if (p != reg && N::is_prim_type_none(ln_->get_type(r.type)) && !memory(reg)) {
        lifted.insert(reg);  // the field types belong to the register's declaration
      }
    }
    Name_set used;
    for (const auto& n : ln_->depth_preorder(ln_->get_root())) {
      if (is_ref(n)) {
        const auto name = ln_->get_name(n);
        used.emplace(name.substr(0, name.find('.')));
      }
    }
    std::vector<std::string> paths(lifted.begin(), lifted.end());
    std::ranges::sort(paths);  // a prefix sorts first; names are deterministic
    for (const auto& p : paths) {
      if (std::ranges::any_of(companions_, [&](const auto& kv) { return covers(kv.first, p); })) {
        continue;
      }
      std::string base;
      bool quoted = false;
      for (const char ch : p) {
        quoted = quoted || ch == '`';
        if (ch != '`') {
          base.push_back(ch == '.' ? '_' : ch);
        }
      }
      std::string nm;
      for (int i = 0; nm.empty() || used.contains(nm); ++i) {
        nm = i == 0 ? absl::StrCat(base, "__next") : absl::StrCat(base, "__next", i);
        nm = quoted ? absl::StrCat("`", nm, "`") : nm;
      }
      used.insert(nm);
      if (p == reg_of(p)) {
        ln_->note_register_source(nm, p);
      }
      companions_.emplace(p, nm);
      decls_[regs_.at(reg_of(p)).last].push_back(p);
    }
  }

  // The companion that holds `path` (itself or a field of it).
  [[nodiscard]] const std::pair<const std::string, std::string>* holder(std::string_view path) const {
    for (const auto& kv : companions_) {
      if (covers(kv.first, path)) {
        return &kv;
      }
    }
    return nullptr;
  }

  Lnast_nid node(const Lnast_nid& parent, Lnast_ntype::Lnast_ntype_int type, const Lnast_nid& at) {
    auto n = out_->add_child(parent, type);
    if (Lnast::srcid_carries(type)) {
      out_->set_srcid(n, ln_->get_srcid(at));
    }
    return n;
  }

  void levels(const Lnast_nid& parent, std::string_view rest) {  // ".a.b" -> const a, const b
    while (!rest.empty()) {
      rest = rest.substr(1);
      const auto k = rest.substr(0, rest.find('.'));
      out_->add_child(parent, Lnast_node::create_const(k));
      rest = rest.substr(k.size());
    }
  }

  std::string tmp() { return std::format("%porder_{}", ++tmp_seq_); }

  // The staging tree replaces this body and keeps its source locator, so names
  // and source ids are copied raw.
  Lnast_nid copy_node(const Lnast_nid& n, const Lnast_nid& parent) {
    const auto type = ln_->get_type(n);
    const auto c = out_->add_child(parent, type);
    if (N::is_ref(type) || N::is_const(type)) {
      out_->set_name_id(c, ln_->get_name_id(n));
    }
    if (Lnast::srcid_carries(type)) {
      out_->set_srcid(c, ln_->get_srcid(n));
    }
    return c;
  }

  void copy_type(const Type& ty, const Lnast_nid& parent) {
    if (ty.nid.is_invalid()) {
      out_->add_child(parent, N::create_prim_type_none());
      return;
    }
    std::function<void(const Lnast_nid&, const Lnast_nid&)> rec = [&](const Lnast_nid& n, const Lnast_nid& p) {
      const auto type = ty.ln->get_type(n);
      auto c = out_->add_child(p, type);
      if (N::is_ref(type) || N::is_const(type)) {
        out_->set_name(c, ty.ln->get_name(n));
      }
      for (auto k : ty.ln->children(n)) {
        rec(k, c);
      }
    };
    rec(ty.nid, parent);
  }

  void copy(const Lnast_nid& n, const Lnast_nid& parent) {
    if (const auto it = reads_.find(n); it != reads_.end()) {
      if (const auto* h = holder(it->second); h != nullptr) {
        // `t`, or `t` and its field levels, inside a statement that takes levels.
        const auto up = ln_->get_type(ln_->get_parent(n));
        const auto rest = std::string_view(it->second).substr(h->first.size());
        const bool leveled = N::is_tuple_get(up) || N::is_attr_get(up);
        out_->add_child(parent, Lnast_node::create_ref(leveled ? h->second : absl::StrCat(h->second, rest)));
        if (leveled) {
          levels(parent, rest);
        }
        return;
      }
    }
    const auto t = ln_->get_type(n);
    if (N::is_tuple_get(t) || N::is_attr_get(t)) {
      const auto dst = ln_->get_first_child(n);
      const auto base = dst.is_invalid() ? dst : ln_->get_sibling_next(dst);
      const auto it = base.is_invalid() ? reads_.end() : reads_.find(base);
      const auto* h = it == reads_.end() ? nullptr : holder(it->second);
      if (h != nullptr) {
        const bool whole = N::is_tuple_get(t) && it->second == h->first;  // no level left: a plain copy
        const auto c = node(parent, whole ? N::create_store() : t, n);
        copy(dst, c);
        copy(base, c);
        if (N::is_attr_get(t)) {
          copy(last_child(n), c);
        }
        return;
      }
    }
    const auto c = copy_node(n, parent);
    for (auto k : ln_->children(n)) {
      copy(k, c);
      if (N::is_stmts(t)) {
        after(k, c);
      }
    }
  }

  // What follows statement `s` in its block.
  void after(const Lnast_nid& s, const Lnast_nid& block) {
    if (const auto it = decls_.find(s); it != decls_.end()) {
      for (const auto& p : it->second) {
        declare(p, block, s);
      }
    }
    if (const auto it = ref_args_.find(s); it != ref_args_.end()) {
      for (const auto& v : it->second) {
        if (const auto* h = holder(ln_->get_name(v)); h != nullptr) {
          auto st = node(block, N::create_store(), s);
          out_->add_child(st, Lnast_node::create_ref(ln_->get_name(v)));
          out_->add_child(st, Lnast_node::create_ref(h->second));
        }
      }
    }
    if (const auto it = writes_.find(s); it != writes_.end()) {
      const std::string w = it->second;
      for (const auto& [p, nm] : companions_) {
        if (covers(p, w)) {
          mirror(s, block, nm, std::string_view(w).substr(p.size()));
        } else if (covers(w, p)) {
          mirror_part(s, block, nm, std::string_view(p).substr(w.size()));
        }
      }
    }
  }

  void declare(const std::string& p, const Lnast_nid& block, const Lnast_nid& at) {
    const std::string reg(reg_of(p));
    const auto& r = regs_.at(reg);
    const auto& nm = companions_.at(p);
    auto d = node(block, N::create_declare(), at);
    out_->add_child(d, Lnast_node::create_ref(nm));
    copy_type(type_of(p), d);
    out_->add_child(d, Lnast_node::create_const("mut"));
    std::string init = reg;
    if (p == reg) {
      for (const auto& sp : r.specs) {
        const auto c = copy_node(sp, block);
        for (auto k : ln_->children(sp)) {
          copy(k, c);
        }
        out_->set_name(out_->get_first_child(c), absl::StrCat(nm, ln_->get_name(ln_->get_first_child(sp)).substr(reg.size())));
      }
      if (!r.shape.is_invalid()) {
        const auto fields = tmp();
        const auto c = copy_node(r.shape, block);
        for (auto k : ln_->children(r.shape)) {
          copy(k, c);
        }
        out_->set_name(out_->get_first_child(c), fields);
        auto st = node(block, N::create_store(), at);
        out_->add_child(st, Lnast_node::create_ref(nm));
        out_->add_child(st, Lnast_node::create_ref(fields));
      }
    } else {
      init = tmp();
      auto g = node(block, N::create_tuple_get(), at);
      out_->add_child(g, Lnast_node::create_ref(init));
      out_->add_child(g, Lnast_node::create_ref(reg));
      levels(g, std::string_view(p).substr(reg.size()));
    }
    auto st = node(block, N::create_store(), at);
    out_->add_child(st, Lnast_node::create_ref(nm));
    out_->add_child(st, Lnast_node::create_ref(init));
  }

  // The same write, to the companion.
  void mirror(const Lnast_nid& s, const Lnast_nid& block, const std::string& nm, std::string_view rest) {
    const auto t = ln_->get_type(s);
    if (!N::is_store(t) && !N::is_attr_set(t)) {
      return;  // an operation writes a register through a store
    }
    const auto c = node(block, t, s);
    out_->add_child(c, Lnast_node::create_ref(nm));
    levels(c, rest);
    if (N::is_store(t)) {
      copy(last_child(s), c);
      return;
    }
    for (auto k = ln_->get_sibling_next(ln_->get_first_child(s)); !k.is_invalid(); k = ln_->get_sibling_next(k)) {
      copy(k, c);
    }
  }

  // A write of the whole tuple, to the companion of one of its fields.
  void mirror_part(const Lnast_nid& s, const Lnast_nid& block, const std::string& nm, std::string_view rest) {
    if (!N::is_store(ln_->get_type(s))) {
      return;
    }
    const auto v = last_child(s);
    if (is_const(v)) {
      const auto st = node(block, N::create_store(), s);
      out_->add_child(st, Lnast_node::create_ref(nm));
      copy(v, st);
      return;
    }
    const auto part = tmp();
    const auto g = node(block, N::create_tuple_get(), s);
    out_->add_child(g, Lnast_node::create_ref(part));
    copy(v, g);
    levels(g, rest);
    const auto st = node(block, N::create_store(), s);
    out_->add_child(st, Lnast_node::create_ref(nm));
    out_->add_child(st, Lnast_node::create_ref(part));
  }

  void rebuild() {
    // A by-reference argument is the companion even when no write precedes the call.
    for (const auto& [s, args] : ref_args_) {
      for (const auto& v : args) {
        reads_.emplace(v, std::string(ln_->get_name(v)));
      }
    }
    auto tree = ln_->forest()->create_tree_temp(std::format("porder-{}", ln_->get_top_module_name()));
    out_ = std::make_shared<Lnast>(tree, ln_->get_top_module_name());
    out_->set_root(N::create_top());
    const auto root = out_->get_root();
    out_->set_srcid(root, ln_->get_srcid(ln_->get_root()));
    for (auto c : ln_->children(ln_->get_root())) {
      copy(c, root);
    }
    ln_->replace_body(out_);
  }

  std::shared_ptr<Lnast> ln_;
  std::shared_ptr<Lnast> out_;
  const std::vector<std::shared_ptr<Lnast>>* units_;
  inline static thread_local int depth_ = 0;
  int tmp_seq_ = 0;
  bool types_loaded_ = false;
  absl::flat_hash_map<std::string, Type> types_;
  absl::flat_hash_map<std::string, bool> memory_;
  absl::flat_hash_map<std::string, Reg> regs_;
  absl::flat_hash_set<Lnast_nid> shape_;                // field lists stored by a declaration
  Name_set needed_;                                     // paths read after a write
  Name_set ref_paths_;                                  // registers handed to a call by reference
  absl::flat_hash_map<Lnast_nid, std::string> reads_;   // base ref -> path
  absl::flat_hash_map<Lnast_nid, std::string> writes_;  // statement -> path
  absl::flat_hash_map<Lnast_nid, std::vector<Lnast_nid>> ref_args_;
  absl::btree_map<std::string, std::string> companions_;            // path -> variable
  absl::flat_hash_map<Lnast_nid, std::vector<std::string>> decls_;  // declare -> companions it starts
};

}  // namespace

void lower_program_order(const std::shared_ptr<Lnast>& lnast, const std::vector<std::shared_ptr<Lnast>>* all_units) {
  if (lnast->is_verilog_origin()) {
    return;
  }
  Program_order(lnast, all_units).run();
}

}  // namespace upass
