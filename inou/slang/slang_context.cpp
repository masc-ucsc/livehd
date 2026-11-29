//  This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Shared Slang_context plumbing: root walk, naming, constant evaluation,
// provenance and diagnostics. The per-concern lowering code lives in
// slang_structure/stmt/expr/lvalue/types.cpp (todo/ 2s subtask A).

#include "slang_context.hpp"

#include <algorithm>
#include <cctype>
#include <deque>
#include <set>
#include <utility>

#include "diag.hpp"
#include "iassert.hpp"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang_location.hpp"
#include "str_tools.hpp"

void Slang_context::process_root(const slang::ast::RootSymbol& root) {
  // flat_top_io keys on the ELABORATION ROOTS, not on the `top` label: the
  // callers that need it (generated-vs-original Verilog equivalence) do not
  // always pass one, and slang already knows which modules are tops.
  for (auto inst : root.topInstances) {
    top_defs_.insert(std::string(inst->getDefinition().name));
  }
  scan_hier_refs(root);  // a child lowers before its parent reads it
  for (auto inst : root.topInstances) {
    lower_module(*inst);
  }
  hoist_plusargs(root);
  emit_package_units();  // one namespace .prp per referenced package (pub comptime consts)
}

// Emit one Pyrope NAMESPACE unit per package whose parameters this compile
// referenced by name (see package_param_ref). Each is a file of
// `pub comptime const PARAM[:type] = <defining expr | value>` — the export side
// of the `pkg.PARAM` provenance refs; the importing module unit carries the
// matching `const pkg = import("pkg")` (get_imported_packages → prp_writer).
//
// Fidelity riders (M2): a param's DEFINING EXPRESSION is preserved as readable
// text (`TXFMA_B19 - TXFMA_B24`) when render_const_expr can prove it value-
// faithful; the params an expression references join the emitted set (closure);
// consts print in SOURCE order; an explicit SV width becomes a `:uN`/`:sN`
// type. pub_values_ always carries the FOLDED literals (the import machinery
// consumes them), so recompile semantics never depend on the expression text.
void Slang_context::emit_package_units() {
  // ── closure: pull in params referenced by kept defining expressions ─────────
  struct Pinfo {
    std::string              value;      // folded literal (pyrope text)
    std::string              expr;       // defining expression text ("" → print the value)
    std::string              type;       // "u5"-style type text ("" → none)
    std::vector<std::string> same_refs;  // same-package names the expr reads
  };
  std::map<std::string, std::map<std::string, Pinfo>> needed;
  std::map<std::string, std::set<std::string>>        unit_imports;  // pkg → cross-pkg imports
  std::deque<std::pair<std::string, std::string>>     work;
  for (const auto& [pkg_name, params] : referenced_pkg_params_) {
    for (const auto& [param_name, value] : params) {
      needed[pkg_name][param_name].value = value;
      work.emplace_back(pkg_name, param_name);
    }
  }
  // Would importing `to` from `from` create an import cycle among the units?
  auto creates_cycle = [&](const std::string& from, const std::string& to) {
    std::vector<std::string> stack{to};
    std::set<std::string>    seen;
    while (!stack.empty()) {
      auto cur = stack.back();
      stack.pop_back();
      if (cur == from) {
        return true;
      }
      if (!seen.insert(cur).second) {
        continue;
      }
      if (auto it = unit_imports.find(cur); it != unit_imports.end()) {
        stack.insert(stack.end(), it->second.begin(), it->second.end());
      }
    }
    return false;
  };
  // lower_module scopes eval_ctx_ per body and restores it to empty before we
  // run, but render_const_expr's literal/conversion checks need try_eval — give
  // the closure a package-scoped context (restored at the end).
  auto saved_eval = std::move(eval_ctx_);
  while (!work.empty()) {
    auto [pkg_name, param_name] = work.front();
    work.pop_front();
    auto sit = referenced_pkg_syms_.find(pkg_name);
    if (sit == referenced_pkg_syms_.end()) {
      continue;
    }
    const auto* pkg  = sit->second;
    const auto* msym = pkg->find(param_name);
    if (msym == nullptr) {
      continue;
    }
    eval_ctx_.emplace(pkg->asSymbol(), slang::ast::EvalFlags::CacheResults);
    auto& pi = needed[pkg_name][param_name];
    if (pi.value.empty()) {  // closure-added: compute the folded literal
      const auto* cv = package_const_value(*msym);
      if (cv == nullptr || !cv->isInteger()) {
        needed[pkg_name].erase(param_name);
        continue;
      }
      pi.value = const_text(cv->integer());
    }
    // type: an explicit SV width (anything but the bare-int default) prints
    if (msym->kind == slang::ast::SymbolKind::Parameter || msym->kind == slang::ast::SymbolKind::EnumValue) {
      const auto& t = msym->as<slang::ast::ValueSymbol>().getType();
      if (t.isIntegral()) {
        auto ti = tinfo(t);
        if (!(ti.bits == 32 && ti.is_signed)) {  // skip the plain-`int` default
          pi.type = absl::StrCat(ti.is_signed ? "S" : "U", ti.bits);
        }
      }
    }
    // defining expression (Parameter only; an enum member's value is its face)
    if (msym->kind != slang::ast::SymbolKind::Parameter) {
      continue;
    }
    const auto* init = msym->as<slang::ast::ValueSymbol>().getInitializer();
    if (init == nullptr) {
      continue;
    }
    {  // a bare (possibly negated / converted) literal: the folded value IS the source form
      const auto* lit = init;
      while (lit->kind == slang::ast::ExpressionKind::Conversion) {
        lit = &lit->as<slang::ast::ConversionExpression>().operand();
      }
      if (lit->kind == slang::ast::ExpressionKind::UnaryOp) {
        const auto& u = lit->as<slang::ast::UnaryExpression>();
        if (u.op == slang::ast::UnaryOperator::Minus || u.op == slang::ast::UnaryOperator::Plus) {
          lit = &u.operand();
        }
      }
      while (lit->kind == slang::ast::ExpressionKind::Conversion) {
        lit = &lit->as<slang::ast::ConversionExpression>().operand();
      }
      if (lit->kind == slang::ast::ExpressionKind::IntegerLiteral) {
        continue;
      }
    }
    std::set<std::string>                                                 imps;
    std::vector<std::pair<const slang::ast::PackageSymbol*, std::string>> refs;
    auto                                                                  r = render_const_expr(*init, pkg, imps, refs);
    if (!r) {
      continue;
    }
    const auto* cv  = package_const_value(*msym);
    auto        v64 = (cv != nullptr && cv->isInteger()) ? cv->integer().as<int64_t>() : std::optional<int64_t>{};
    if (!v64 || *v64 != r->second) {
      continue;  // render not value-faithful — keep the literal
    }
    bool imports_ok = true;
    for (const auto& ip : imps) {
      if (creates_cycle(pkg_name, ip)) {
        imports_ok = false;  // cross-package cycle — keep the literal
        break;
      }
    }
    if (!imports_ok) {
      continue;
    }
    pi.expr = r->first;
    for (const auto& ip : imps) {
      unit_imports[pkg_name].insert(ip);
    }
    for (const auto& [rpkg, rname] : refs) {
      std::string rpkg_name(rpkg->name);
      if (rpkg == pkg) {
        pi.same_refs.push_back(rname);
      }
      if (needed[rpkg_name].count(rname) == 0) {
        referenced_pkg_syms_.emplace(rpkg_name, rpkg);
        needed[rpkg_name][rname];  // value filled when its work item runs
        work.emplace_back(rpkg_name, rname);
      }
    }
  }
  eval_ctx_ = std::move(saved_eval);
  // ── emission: one namespace unit per package, consts in SOURCE order ────────
  for (const auto& [pn, aliases] : referenced_pkg_types_) {
    needed[pn];  // a package referenced ONLY via port-dim aliases still emits a unit
  }
  for (const auto& [pkg_name, params] : needed) {
    if (params.empty() && referenced_pkg_types_.count(pkg_name) == 0u) {
      continue;
    }
    auto saved_builder = std::move(builder_);
    builder_           = Lnast_builder();
    builder_.lnast     = std::make_shared<Lnast>(pkg_name);  // no lambda_kind → a namespace unit
    builder_.lnast->set_package_unit();
    builder_.lnast->set_pending_srcid(hhds::SourceId_invalid);
    auto root          = builder_.lnast->set_root(Lnast_ntype::create_top());
    builder_.idx_stmts = builder_.lnast->add_child(root, Lnast_ntype::create_stmts());
    if (auto uit = unit_imports.find(pkg_name); uit != unit_imports.end()) {
      for (const auto& ip : uit->second) {
        builder_.lnast->add_imported_package(ip);
      }
    }
    std::vector<std::pair<std::string, std::string>> pub_vals;
    absl::flat_hash_map<std::string, std::string>    expr_m;
    absl::flat_hash_map<std::string, std::string>    type_m;
    std::set<std::string>                            emitted;
    auto                                             emit_one = [&](const std::string& param_name, const Pinfo& pi) {
      // `const` binds its value from a SEPARATE store, not the declare init
      // (only `reg` folds the init into the declare — prp2lnast). A declare-init
      // const does not bind as a known comptime value, so harvest_pub_values
      // rejects it.
      builder_.create_declare_stmts(param_name, "const comptime", "", "");
      builder_.create_assign_stmts(param_name, pi.value);
      builder_.lnast->add_pub(param_name, "value");
      pub_vals.emplace_back(param_name, pi.value);
      // a defining expr may only read names DECLARED ABOVE it in this file
      const bool refs_ok
          = std::all_of(pi.same_refs.begin(), pi.same_refs.end(), [&](const std::string& n) { return emitted.count(n) != 0; });
      if (!pi.expr.empty() && refs_ok) {
        expr_m.emplace(param_name, pi.expr);
      }
      if (!pi.type.empty()) {
        type_m.emplace(param_name, pi.type);
      }
      emitted.insert(param_name);
    };
    // source order: walk the package's members; the scope exposes enum members
    // transparently, so anything unmatched falls back to a name-ordered tail.
    if (auto sit = referenced_pkg_syms_.find(pkg_name); sit != referenced_pkg_syms_.end()) {
      for (const auto& member : sit->second->members()) {
        std::string nm(member.name);
        if (auto pit = params.find(nm); pit != params.end() && emitted.count(nm) == 0 && !pit->second.value.empty()) {
          emit_one(nm, pit->second);
        }
      }
    }
    for (const auto& [param_name, pi] : params) {
      if (emitted.count(param_name) == 0 && !pi.value.empty()) {
        emit_one(param_name, pi);
      }
    }
    // Port-dim scalar type aliases (`pub type VPU_FCMD_SZ_T = u7`): pub kind
    // "type", carrying NO value. The range is emitted structurally, as the
    // declare's `prim_type_int(max, 0)` — the same shape the Pyrope front-end
    // produces — so the import machinery reads it off the tree via
    // Lnast::pub_type_face. The `uN` print text rides package_const_types_.
    if (auto tit = referenced_pkg_types_.find(pkg_name); tit != referenced_pkg_types_.end()) {
      for (const auto& [alias, face_text] : tit->second) {
        builder_.create_declare_stmts(alias, "type", face_text.first, "0");
        builder_.lnast->add_pub(alias, "type");
        type_m.emplace(alias, face_text.second);
      }
    }
    // Stamp pub_values_ NOW: the prp_writer's package-unit path reads only
    // get_pub_values(), and the constprop harvest that normally fills it does
    // not run with compile.upass.constprop=0 (its skip guard tolerates a
    // pre-stamped unit, so constprop=1 is unaffected).
    builder_.lnast->set_pub_values(std::move(pub_vals));
    builder_.lnast->set_package_const_exprs(std::move(expr_m));
    builder_.lnast->set_package_const_types(std::move(type_m));
    ordered_lnasts_.push_back(builder_.lnast);
    builder_ = std::move(saved_builder);
  }
  referenced_pkg_params_.clear();
  referenced_pkg_syms_.clear();
  referenced_pkg_types_.clear();
}

void Slang_context::fill_unknown_stubs() {
  for (auto& [callee, itf] : unknown_interfaces_) {
    auto& stub    = *itf.stub;
    auto  root    = stub.set_root(Lnast_ntype::create_top());
    auto  io      = stub.add_child(root, Lnast_ntype::create_io());
    auto  inputs  = stub.add_child(io, Lnast_ntype::create_tuple_add());
    auto  outputs = stub.add_child(io, Lnast_ntype::create_tuple_add());
    stub.add_child(root, Lnast_ntype::create_stmts());
    for (const auto& name : itf.order) {
      const auto& p     = itf.ports.at(name);
      auto        entry = stub.add_child(p.is_out ? outputs : inputs, Lnast_ntype::create_store());
      stub.add_child(entry, Lnast_node::create_ref(ref_name_of_raw(name)));
      stub.add_child(entry, Lnast_node::create_const("nil"));
      auto ty = stub.add_child(entry, Lnast_ntype::create_prim_type_int());
      stub.add_child(ty, Lnast_node::create_const(int_max_str(p.bits, p.is_signed)));
      stub.add_child(ty, Lnast_node::create_const(int_min_str(p.bits, p.is_signed)));
    }
  }
}

std::vector<std::shared_ptr<Lnast>> Slang_context::pick_lnast() {
  fill_unknown_stubs();
  std::vector<std::shared_ptr<Lnast>> v = std::move(ordered_lnasts_);
  ordered_lnasts_.clear();
  lowered_.clear();
  unknown_interfaces_.clear();
  module_names_.clear();
  module_names_used_.clear();
  return v;
}

// ── naming ────────────────────────────────────────────────────────────────────

// Escaped Verilog identifiers (`\a[0] `) carry non-identifier characters;
// the LNAST ref-text contract wants those backtick-quoted (the form
// prp2lnast emits). WHITESPACE cannot ride even inside the quotes (the dump
// tokenizer splits on it), so map it to '_' BEFORE uniquing — that way two
// distinct raws that sanitize alike still get uniquing suffixes.
//
// Slang includes Verilog's leading escape introducer in Symbol::name. It is
// lexical syntax, not part of the identifier: `\state.field ` and Pyrope's
// backticked `state.field` denote the same RTL object. Drop it before quoting;
// retaining it made a Verilog -> Pyrope -> Verilog reread silently rename every
// escaped state cut to `\state.field`, defeating sequential correspondence.
//
// '.' is deliberately NOT sanitized. It used to be, because the bundle-path
// split read it as a field separator; `bundle_key::find_top_dot` now skips
// dots inside `` `…` `` and quote_if_needed below quotes any name carrying
// one. Folding it to '_' cost the RTL spelling for no remaining reason:
// `\mem.a` reached the LGraph as `mem_a`, so a design compared against the
// Pyrope that generated it (whose detupled memory IS `mem.a`) lost every
// state name pair and fell back to structural matching.
static std::string sanitize_name(std::string name) {
  if (!name.empty() && name.front() == '\\') {
    name.erase(name.begin());
  }
  for (auto& c : name) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      c = '_';
    }
  }
  return name;
}

static std::string quote_if_needed(std::string name) {
  bool plain = !name.empty();
  for (const char c : name) {
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '_')) {
      plain = false;
      break;
    }
  }
  if (plain && std::isdigit(static_cast<unsigned char>(name.front()))) {
    plain = false;
  }
  return plain ? name : absl::StrCat("`", name, "`");
}

std::string Slang_context::ref_name_of_raw(std::string_view raw) { return quote_if_needed(sanitize_name(std::string(raw))); }

std::string Slang_context::lname_of(const slang::ast::Symbol& sym) {
  auto it = sym_lname_.find(&sym);
  if (it != sym_lname_.end()) {
    return it->second;
  }
  // A child's signal has no name here; only read_xmr may reach it.
  if (body_ != nullptr && (sym.kind == slang::ast::SymbolKind::Variable || sym.kind == slang::ast::SymbolKind::Net)) {
    const auto hops = xmr_hops(sym.as<slang::ast::ValueSymbol>(), *body_);
    if (!hops || !hops->empty()) {
      emit_unsupported(sym.location,
                       "unsupported-hierarchical-reference",
                       "'" + sym.getHierarchicalPath() + "' is accessed from another module in a form --reader slang cannot lower",
                       "only whole reads of a child instance's signal are supported");
    }
  }

  // The escape introducer belongs to the RAW symbol name, so it must be dropped
  // BEFORE the generate-block prefix is prepended — sanitize_name only sees the
  // front of the concatenation, and inside a genblk that front is the prefix.
  std::string_view raw = sym.name;
  if (!raw.empty() && raw.front() == '\\') {
    raw.remove_prefix(1);
  }
  std::string base = sanitize_name(absl::StrCat(genblk_prefix_, raw));
  if (base.empty()) {
    base = "_anon";
  }
  // A user symbol whose sanitized name sits in LiveHD's reserved tmp namespace
  // (Lnast::is_tmp — a leading `%`, e.g. from an escaped Verilog id `\%x`) would
  // make every "<base>_sN" uniquing candidate also a temp, so the loop below
  // would spin forever. Push such a name out of the tmp namespace once, before
  // uniquing. (A `___`-leading name is now an ordinary identifier, not a temp.)
  if (Lnast::is_tmp(base)) {
    base.insert(0, "usr");  // "%x" -> "usr%x"
  }
  std::string name = base;
  int         n    = 0;
  while (used_names_.contains(name) || Lnast::is_tmp(name)) {
    name = absl::StrCat(base, "_s", ++n);
  }
  used_names_.insert(name);
  name = quote_if_needed(std::move(name));
  sym_lname_.emplace(&sym, name);
  return name;
}

std::string Slang_context::reg_net_of(const slang::ast::Symbol& sym) {
  if (auto it = partial_reg_shadow_.find(&sym); it != partial_reg_shadow_.end()) {
    return it->second;
  }
  return lname_of(sym);
}

std::string Slang_context::write_target_of(const slang::ast::Symbol& sym) {
  if (auto it = blocking_values_.find(&sym); it != blocking_values_.end()) {
    return it->second;
  }
  // Only an EDGE process writes the flop. A continuous assign (and a comb
  // process, which cannot legally share bits with the flop anyway) drives the
  // composite the reads resolve to.
  if (proc_kind_ == Proc_kind::seq) {
    return reg_net_of(sym);
  }
  return lname_of(sym);
}

std::string Slang_context::fresh_local(std::string_view stem) {
  std::string name = absl::StrCat("_", stem, "_", ++local_cnt_);
  while (used_names_.contains(name)) {
    name = absl::StrCat("_", stem, "_", ++local_cnt_);
  }
  used_names_.insert(name);
  return name;
}

std::string Slang_context::unique_suffixed(std::string_view base, std::string_view suffix) {
  std::string name = absl::StrCat(base, suffix);
  for (int n = 0; used_names_.contains(name); ++n) {
    name = absl::StrCat(base, suffix, n);
  }
  used_names_.insert(name);
  return name;
}

std::string Slang_context::suffixed_ref_of(std::string_view lname, std::string_view suffix) {
  std::string_view stem = lname;
  if (!stem.empty() && stem.front() == '`') {
    stem = stem.substr(1, stem.size() - 2);
  }
  return ref_name_of_raw(unique_suffixed(stem, suffix));
}

std::string Slang_context::to_int_value(const std::string& v) {
  if (!is_bool_value(v)) {
    return v;
  }
  if (v == "true") {
    return "1";
  }
  if (v == "false") {
    return "0";
  }
  // bool -> 0/1 through a branch-merged local (tolg: one mux).
  auto l = fresh_local("b2i");
  builder_.create_declare_stmts(l, "mut", "", "");
  auto if_nid = builder_.create_if_stmt(false);
  builder_.add_if_cond(if_nid, v);
  auto then_stmts = builder_.add_if_stmts(if_nid);
  builder_.push_stmts(then_stmts);
  builder_.create_assign_stmts(l, "1");
  builder_.pop_stmts();
  auto else_stmts = builder_.add_if_stmts(if_nid);
  builder_.push_stmts(else_stmts);
  builder_.create_assign_stmts(l, "0");
  builder_.pop_stmts();
  return l;
}

// ── constant evaluation ──────────────────────────────────────────────────────

namespace {
// The scope `const` variables (is_scope_const_variable) a tree reads, with the
// first read's range. follow_calls also walks the bodies of the user
// functions/tasks it calls (their reads lower inline). A nested instance
// contributes only its port connections: its body lowers on its own.
struct Const_variable_refs : public slang::ast::ASTVisitor<Const_variable_refs, slang::ast::VisitFlags::AllGood> {
  std::vector<std::pair<const slang::ast::ValueSymbol*, slang::SourceRange>> refs;
  absl::flat_hash_set<const slang::ast::Symbol*>                             seen;
  absl::flat_hash_set<const slang::ast::SubroutineSymbol*>                   subs;
  bool                                                                       follow_calls = false;

  void handle(const slang::ast::ValueExpressionBase& e) {
    if (is_scope_const_variable(e.symbol) && seen.insert(&e.symbol).second) {
      refs.emplace_back(&e.symbol, e.sourceRange);
    }
  }
  void handle(const slang::ast::CallExpression& c) {
    visitDefault(c);
    if (follow_calls && !c.isSystemCall()) {
      const auto* sub = std::get<0>(c.subroutine);
      if (sub != nullptr && subs.insert(sub).second) {
        sub->visit(*this);
      }
    }
  }
  void handle(const slang::ast::InstanceSymbol& inst) { inst.visitExprs(*this); }
  void handle(const slang::ast::GenerateBlockSymbol& g) {
    if (!g.isUninstantiated) {
      visitDefault(g);
    }
  }
};
}  // namespace

std::optional<slang::SVInt> Slang_context::const_variable_value(const slang::ast::Symbol& sym) {
  if (!is_scope_const_variable(sym)) {
    return std::nullopt;
  }
  if (auto it = const_var_cache_.find(&sym); it != const_var_cache_.end()) {
    return it->second;
  }
  if (!const_var_visiting_.insert(&sym).second) {
    return std::nullopt;  // a cyclic initializer (slang reports it)
  }
  auto fold = [&]() -> std::optional<slang::SVInt> {
    const auto& var  = sym.as<slang::ast::VariableSymbol>();
    const auto* init = var.getInitializer();
    const auto& type = var.getType();
    if (init == nullptr || !type.isIntegral()) {
      return std::nullopt;
    }
    // slang's evaluator does not fold a const-variable read, so bind every
    // such variable the initializer reads to its own (recursively folded)
    // value first: `const T B = {A, 2'b01};`.
    Const_variable_refs deps;
    init->visit(deps);
    slang::ast::EvalContext ctx(sym);
    for (const auto& [dep, range] : deps.refs) {
      auto dv = const_variable_value(*dep);
      if (!dv) {
        return std::nullopt;
      }
      ctx.createLocal(dep, slang::ConstantValue(*dv));
    }
    auto cv = init->eval(ctx);
    if (cv.bad() || !cv.isInteger()) {
      return std::nullopt;
    }
    auto conv = cv.convertToInt(type.getBitWidth(), type.isSigned(), type.isFourState());
    if (!conv.isInteger()) {
      return std::nullopt;
    }
    return conv.integer();
  };
  auto v = fold();
  const_var_visiting_.erase(&sym);
  const_var_cache_.insert_or_assign(&sym, v);
  return v;
}

void Slang_context::bind_const_variables(const slang::ast::InstanceBodySymbol& body) {
  // One walk per module. The bindings stay for the whole module (eval_ctx_ is
  // per module), so tier-1 try_eval folds reads of them directly with no
  // per-expression retry.
  Const_variable_refs refs;
  refs.follow_calls = true;
  body.visit(refs);
  for (const auto& [sym, range] : refs.refs) {
    if (eval_ctx_->findLocal(sym) != nullptr) {
      continue;
    }
    if (auto v = const_variable_value(*sym)) {
      eval_ctx_->createLocal(sym, slang::ConstantValue(*v));
      continue;
    }
    if (is_package_const_variable(*sym)) {
      emit_unsupported(range,
                       "package-const-not-folded",
                       absl::StrCat("the package `const` variable `",
                                    sym->name,
                                    "` has no value the slang reader can fold (it would read as `?`)"),
                       "only an integral `const` whose initializer is a constant expression of literals, parameters and other "
                       "such constants folds (a constant function reading one does not); use a `localparam` instead");
    }
  }
}

std::optional<slang::ConstantValue> Slang_context::try_eval(const slang::ast::Expression& expr) {
  if (!eval_ctx_) {
    return std::nullopt;
  }
  auto cv = expr.eval(*eval_ctx_);
  if (cv.bad()) {
    return std::nullopt;
  }
  return cv;
}

std::optional<int64_t> Slang_context::try_eval_int(const slang::ast::Expression& expr) {
  auto cv = try_eval(expr);
  if (!cv || !cv->isInteger()) {
    return std::nullopt;
  }
  return cv->integer().as<int64_t>();
}

std::string Slang_context::const_text(const slang::SVInt& svint) {
  if (svint.hasUnknown()) {
    // x/z bits ride as `?` in an explicitly-signed binary literal (bare 0b is
    // invalid pyrope; hlop enforces 0ub/0sb).
    auto        buffer = svint.toString(slang::LiteralBase::Binary, false);
    std::string body(buffer.data(), buffer.size());
    for (auto& c : body) {
      if (c == 'x' || c == 'X' || c == 'z' || c == 'Z') {
        c = '?';
      }
    }
    if (svint.isSigned() && svint.isNegative()) {
      // A negative pattern with unknowns cannot ride a plain 0sb literal
      // (pyrope literals are magnitude-form); print sign-extended unsigned.
      return absl::StrCat("0ub", body);
    }
    return absl::StrCat(svint.isSigned() ? "0sb" : "0ub", body);
  }

  if (svint.isNegative() || svint.getMinRepresentedBits() < 8) {  // small numbers in decimal (easier to read)
    auto buffer = svint.toString(slang::LiteralBase::Decimal, false);
    return std::string(buffer.data(), buffer.size());
  }

  auto buffer = svint.toString(slang::LiteralBase::Hex, false);
  return absl::StrCat("0x", std::string_view(buffer.data(), buffer.size()));
}

// ── provenance + diagnostics ─────────────────────────────────────────────────

hhds::SourceId Slang_context::mint_loc(slang::SourceRange range) {
  if (sm_ == nullptr || builder_.lnast == nullptr) {
    return hhds::SourceId_invalid;
  }
  return livehd::slang_loc::mint(builder_.lnast->source_locator(), *sm_, range, &src_ingest_);
}

void Slang_context::set_pending_loc(slang::SourceRange range) {
  if (builder_.lnast) {
    builder_.lnast->set_pending_srcid(mint_loc(range));
  }
}

void Slang_context::clear_pending_loc() {
  if (builder_.lnast) {
    builder_.lnast->set_pending_srcid(hhds::SourceId_invalid);
  }
}

void Slang_context::emit_unsupported(slang::SourceRange range, std::string_view code, std::string message, std::string_view hint) {
  module_failed_ = true;
  livehd::diag::Span span;
  if (sm_ != nullptr) {
    span = livehd::slang_loc::span_of(*sm_, range);
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                     .code     = std::string(code),
                                                     .category = "unsupported",
                                                     .pass     = "inou.slang",
                                                     .message  = std::move(message),
                                                     .span     = std::move(span),
                                                     .hint     = std::string(hint)});
}

void Slang_context::emit_error(slang::SourceRange range, std::string_view code, std::string_view category, std::string message,
                               std::string_view hint) {
  module_failed_ = true;
  livehd::diag::Span span;
  if (sm_ != nullptr) {
    span = livehd::slang_loc::span_of(*sm_, range);
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::error,
                                                     .code     = std::string(code),
                                                     .category = std::string(category),
                                                     .pass     = "inou.slang",
                                                     .message  = std::move(message),
                                                     .span     = std::move(span),
                                                     .hint     = std::string(hint)});
}

void Slang_context::emit_note(slang::SourceRange range, std::string_view code, std::string_view category, std::string message,
                              std::string_view hint) {
  livehd::diag::Span span;
  if (sm_ != nullptr) {
    span = livehd::slang_loc::span_of(*sm_, range);
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::note,
                                                     .code     = std::string(code),
                                                     .category = std::string(category),
                                                     .pass     = "inou.slang",
                                                     .message  = std::move(message),
                                                     .span     = std::move(span),
                                                     .hint     = std::string(hint)});
}

void Slang_context::emit_warning(slang::SourceRange range, std::string_view code, std::string_view category, std::string message,
                                 std::string_view hint) {
  livehd::diag::Span span;
  if (sm_ != nullptr) {
    span = livehd::slang_loc::span_of(*sm_, range);
  }
  livehd::diag::sink().emit(livehd::diag::Diagnostic{.severity = livehd::diag::Severity::warning,
                                                     .code     = std::string(code),
                                                     .category = std::string(category),
                                                     .pass     = "inou.slang",
                                                     .message  = std::move(message),
                                                     .span     = std::move(span),
                                                     .hint     = std::string(hint)});
}
