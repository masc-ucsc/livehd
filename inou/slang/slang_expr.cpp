// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Rvalue expression lowering. Two-tier constant
// evaluation: slang's own expr.eval() first (parameters, genvars, loop-var
// locals bound in eval_ctx_ fold here), structural LNAST lowering only for
// runtime values. Every lowered value satisfies the invariant that it sits
// in the integer range of its slang type; conversions go through the single
// materialize_conversion seam (slang_types.cpp).

#include <functional>

#include "absl/strings/str_cat.h"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/ConversionExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/symbols/VariableSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang_context.hpp"

using slang::ast::BinaryOperator;
using slang::ast::ExpressionKind;
using slang::ast::UnaryOperator;

namespace {
// A user-function call is eligible for Slang's compile-time evaluator only
// when every referenced value is inherently static (parameter/enum/genvar) or
// a loop variable currently bound as an EvalContext local. Slang evaluates an
// ordinary runtime variable with no known value as X; a function whose final
// fallback return is concrete can then appear spuriously constant.
struct Static_call_arg_scan : public slang::ast::ASTVisitor<Static_call_arg_scan, slang::ast::VisitFlags::AllGood> {
  slang::ast::EvalContext* ctx = nullptr;
  bool all_static = true;

  void handle(const slang::ast::ValueExpressionBase& e) {
    const auto kind = e.symbol.kind;
    if (kind != slang::ast::SymbolKind::Parameter && kind != slang::ast::SymbolKind::EnumValue && kind != slang::ast::SymbolKind::Genvar
        && !is_scope_const_variable(e.symbol) && (ctx == nullptr || ctx->findLocal(&e.symbol) == nullptr)) {
      all_static = false;
    }
  }
};
}  // namespace

const slang::ast::PackageSymbol* Slang_context::owning_package(const slang::ast::Symbol& sym) {
  // Walk out to the owning PACKAGE (a package localparam/parameter/enum member).
  // A module-local symbol has no stable package home, so callers keep folding it.
  const slang::ast::Scope* sc = sym.getParentScope();
  while (sc != nullptr) {
    const auto& ssym = sc->asSymbol();
    if (ssym.kind == slang::ast::SymbolKind::Package) {
      return &ssym.as<slang::ast::PackageSymbol>();
    }
    sc = ssym.getParentScope();
  }
  return nullptr;
}

const slang::ConstantValue* Slang_context::package_const_value(const slang::ast::Symbol& sym) {
  if (sym.kind == slang::ast::SymbolKind::Parameter) {
    return &sym.as<slang::ast::ParameterSymbol>().getValue();
  }
  if (sym.kind == slang::ast::SymbolKind::EnumValue) {
    return &sym.as<slang::ast::EnumValueSymbol>().getValue();
  }
  return nullptr;
}

std::optional<std::pair<std::string, int64_t>> Slang_context::render_const_expr(
    const slang::ast::Expression& e, const slang::ast::PackageSymbol* home, std::set<std::string>& imports_out,
    std::vector<std::pair<const slang::ast::PackageSymbol*, std::string>>& refs_out) {
  switch (e.kind) {
    case ExpressionKind::IntegerLiteral: {
      auto cv = try_eval(e);
      if (!cv || !cv->isInteger()) {
        return std::nullopt;
      }
      auto v = cv->integer().as<int64_t>();
      if (!v) {
        return std::nullopt;
      }
      return std::make_pair(const_text(cv->integer()), *v);
    }
    case ExpressionKind::NamedValue       :
    case ExpressionKind::HierarchicalValue: {
      const auto& sym = interface_signal(e.as<slang::ast::ValueExpressionBase>().symbol);
      const auto* cv = package_const_value(sym);
      if (cv == nullptr || !cv->isInteger()) {
        return std::nullopt;
      }
      auto v = cv->integer().as<int64_t>();
      if (!v) {
        return std::nullopt;
      }
      const auto* pkg = owning_package(sym);
      if (pkg == nullptr) {
        return std::nullopt;
      }
      refs_out.emplace_back(pkg, std::string(sym.name));
      if (pkg == home) {
        return std::make_pair(std::string(sym.name), *v);
      }
      imports_out.insert(std::string(pkg->name));
      return std::make_pair(absl::StrCat(pkg->name, ".", sym.name), *v);
    }
    case ExpressionKind::UnaryOp: {
      const auto& u = e.as<slang::ast::UnaryExpression>();
      auto r = render_const_expr(u.operand(), home, imports_out, refs_out);
      if (!r) {
        return std::nullopt;
      }
      if (u.op == UnaryOperator::Plus) {
        return r;
      }
      if (u.op == UnaryOperator::Minus && r->second != INT64_MIN) {
        return std::make_pair(absl::StrCat("(-", r->first, ")"), -r->second);
      }
      return std::nullopt;  // ~ is width-bound in SV — not value-faithful unbounded
    }
    case ExpressionKind::BinaryOp: {
      const auto& b = e.as<slang::ast::BinaryExpression>();
      auto l = render_const_expr(b.left(), home, imports_out, refs_out);
      if (!l) {
        return std::nullopt;
      }
      auto r = render_const_expr(b.right(), home, imports_out, refs_out);
      if (!r) {
        return std::nullopt;
      }
      __int128 wide = 0;
      const char* op = nullptr;
      switch (b.op) {
        case BinaryOperator::Add:
          op = "+";
          wide = static_cast<__int128>(l->second) + r->second;
          break;
        case BinaryOperator::Subtract:
          op = "-";
          wide = static_cast<__int128>(l->second) - r->second;
          break;
        case BinaryOperator::Multiply:
          op = "*";
          wide = static_cast<__int128>(l->second) * r->second;
          break;
        case BinaryOperator::LogicalShiftLeft:
          if (r->second < 0 || r->second > 62) {
            return std::nullopt;
          }
          op = "<<";
          wide = static_cast<__int128>(l->second) << r->second;
          break;
        case BinaryOperator::LogicalShiftRight:
        case BinaryOperator::ArithmeticShiftRight:
          // pyrope >> is arithmetic; a logical shift of a NEGATIVE fixed-width
          // value differs, so only pass non-negative lhs through as logical.
          if (r->second < 0 || r->second > 62 || (b.op == BinaryOperator::LogicalShiftRight && l->second < 0)) {
            return std::nullopt;
          }
          op = ">>";
          wide = l->second >> r->second;
          break;
        default: return std::nullopt;  // /, %, &, |, … : width/sign semantics not value-faithful
      }
      if (wide < INT64_MIN || wide > INT64_MAX) {
        return std::nullopt;
      }
      return std::make_pair(absl::StrCat("(", l->first, " ", op, " ", r->first, ")"), static_cast<int64_t>(wide));
    }
    case ExpressionKind::Conversion: {
      auto inner = render_const_expr(e.as<slang::ast::ConversionExpression>().operand(), home, imports_out, refs_out);
      if (!inner) {
        return std::nullopt;
      }
      auto whole = try_eval(e);
      if (!whole || !whole->isInteger()) {
        return std::nullopt;
      }
      auto wv = whole->integer().as<int64_t>();
      if (!wv || *wv != inner->second) {
        return std::nullopt;  // value-changing cast — fold instead
      }
      return inner;
    }
    default: return std::nullopt;  // $clog2, concat, replication, … : fold
  }
}

std::optional<std::string> Slang_context::package_symbol_ref(const slang::ast::Symbol& sym) {
  if (!options_.preserve_param_provenance) {
    return std::nullopt;  // WIP feature; default OFF keeps folding (no regression)
  }
  // A MODULE-LOCAL param preserved as a body-level `comptime const` keeps its
  // bare name (emit_local_param_consts declared it at body top).
  if (auto lit = local_param_lname_.find(&sym); lit != local_param_lname_.end()) {
    return lit->second;
  }
  const auto* cv = package_const_value(sym);
  if (cv == nullptr || !cv->isInteger()) {
    return std::nullopt;  // only integral consts carry a scalar pyrope value
  }
  if (cv->integer().hasUnknown()) {
    // A parameter with X/Z don't-care bits (an instruction-encoding mask):
    // fold the 4-state literal inline instead of a symbolic `pkg.PARAM` — the
    // recompile's import machinery cannot materialize an unknown-bit pub
    // const as a hardware driver.
    return std::nullopt;
  }
  const auto* pkg = owning_package(sym);
  if (pkg == nullptr) {
    return std::nullopt;
  }
  std::string pkg_name(pkg->name);
  std::string param_name(sym.name);
  referenced_pkg_params_[pkg_name][param_name] = const_text(cv->integer());
  referenced_pkg_syms_[pkg_name] = pkg;
  builder_.lnast->add_imported_package(pkg_name);
  return absl::StrCat(pkg_name, ".", param_name);
}

std::optional<std::string> Slang_context::package_param_ref(const slang::ast::Expression& expr) {
  if (!options_.preserve_param_provenance) {
    return std::nullopt;
  }
  // Peel conversions (an implicit width cast around the bare ref); whether they
  // were value-preserving is checked against the whole expression's value below.
  const slang::ast::Expression* e = &expr;
  bool peeled = false;
  while (e->kind == ExpressionKind::Conversion) {
    e = &e->as<slang::ast::ConversionExpression>().operand();
    peeled = true;
  }
  if (e->kind != ExpressionKind::NamedValue && e->kind != ExpressionKind::HierarchicalValue) {
    return std::nullopt;
  }
  const auto& sym = interface_signal(e->as<slang::ast::ValueExpressionBase>().symbol);
  if (peeled) {
    // Peeling is only sound for VALUE-PRESERVING conversions: a narrowing cast
    // like 4'(P) with P=300 evaluates to 12, and emitting the symbolic ref
    // would read back as 300 — a miscompile. Compare the whole expression's
    // folded value against the bare symbol's; any mismatch keeps the fold (the
    // structural Conversion lowering preserves those symbolically instead).
    const auto* cv = package_const_value(sym);
    if (cv == nullptr || !cv->isInteger()) {
      return std::nullopt;
    }
    auto whole = try_eval(expr);
    if (!whole || !whole->isInteger() || const_text(whole->integer()) != const_text(cv->integer())) {
      return std::nullopt;
    }
  }
  return package_symbol_ref(sym);
}

bool Slang_context::contains_package_param(const slang::ast::Expression& expr) {
  bool found = false;
  auto check = [this, &found](const slang::ast::Symbol& sym) {
    if (!found && (sym.kind == slang::ast::SymbolKind::Parameter || sym.kind == slang::ast::SymbolKind::EnumValue)
        && (owning_package(sym) != nullptr || local_param_lname_.contains(&sym))) {
      found = true;
    }
  };
  auto v = slang::ast::makeVisitor([&](auto&, const slang::ast::NamedValueExpression& e) { check(e.symbol); },
                                   [&](auto&, const slang::ast::HierarchicalValueExpression& e) { check(e.symbol); });
  expr.visit(v);
  return found;
}

bool Slang_context::structural_preserve_ok(const slang::ast::Expression& expr) {
  switch (expr.kind) {
    case ExpressionKind::NamedValue       :
    case ExpressionKind::HierarchicalValue: return true;  // read_symbol preserves (or folds cleanly)
    case ExpressionKind::UnaryOp          : {
      using slang::ast::UnaryOperator;
      switch (expr.as<slang::ast::UnaryExpression>().op) {
        case UnaryOperator::Plus       :
        case UnaryOperator::Minus      :
        case UnaryOperator::BitwiseNot :
        case UnaryOperator::BitwiseAnd :
        case UnaryOperator::BitwiseOr  :
        case UnaryOperator::BitwiseXor :
        case UnaryOperator::BitwiseNand:
        case UnaryOperator::BitwiseNor :
        case UnaryOperator::BitwiseXnor:
        case UnaryOperator::LogicalNot : return true;
        default                        : return false;  // ++/-- cannot be const anyway
      }
    }
    case ExpressionKind::BinaryOp:
      // Every binop lowers structurally EXCEPT `**` (const power only exists
      // via the tier-1 fold).
      return expr.as<slang::ast::BinaryExpression>().op != BinaryOperator::Power;
    case ExpressionKind::ConditionalOp: return true;
    case ExpressionKind::Conversion   : {
      const auto& conv = expr.as<slang::ast::ConversionExpression>();
      return conv.type->isIntegral() && conv.operand().type->isIntegral();
    }
    case ExpressionKind::Concatenation:
    case ExpressionKind::Replication  : return true;  // a const replication has a const count
    case ExpressionKind::ElementSelect: return expr.as<slang::ast::ElementSelectExpression>().value().type->isIntegral();
    case ExpressionKind::RangeSelect  : return expr.as<slang::ast::RangeSelectExpression>().value().type->isIntegral();
    case ExpressionKind::MemberAccess:
      // only packed-struct member access lowers; packed structs are integral
      return expr.as<slang::ast::MemberAccessExpression>().value().type->isIntegral();
    case ExpressionKind::Call: {
      const auto& call = expr.as<slang::ast::CallExpression>();
      if (!call.isSystemCall()) {
        return false;
      }
      auto name = call.getSubroutineName();
      return name == "$signed" || name == "$unsigned";  // $clog2/$bits/… need the fold
    }
    default: return false;  // assignment patterns, inside, streaming, … keep the fold
  }
}

// Read a select chain of a variable some of whose bits a driver emitted later writes: those come from the settled value.
// The driver's own bits come from what it has written so far.
std::string Slang_context::read_late(const slang::ast::Expression& expr, const Bit_reach& reach) {
  const auto it = late_bits_.find(reach.sym);
  const auto late = std::move(it->second);
  late_bits_.erase(it);  // the lowering below comes here again
  const auto& sym = *reach.sym;
  int uses = 0;
  auto count = slang::ast::makeVisitor([&](auto&, const slang::ast::ValueExpressionBase& value) { uses += &interface_signal(value.symbol) == &sym ? 1 : 0; });
  expr.visit(count);
  const bool nested = uses > 1;  // an index reads other bits of it

  const auto name = lname_of(sym);
  std::string result;
  if (late.leaves || (!nested && late.bits.covers(reach.lo, reach.hi))) {
    if (nested || late.own.overlaps(reach.lo, reach.hi)) {
      emit_unsupported(expr.sourceRange, "unsupported-driver-order",
                       absl::StrCat("a process reads fields of '", sym.name, "' that it writes together with some that a later driver writes"),
                       "read the fields one by one, or give each driver a variable of its own");
    }
    const auto here = sym_lname_[&sym];
    const bool bundle = bundle_proc_writes_.erase(&sym) != 0 && bundle_out_resolved_.contains(&sym);
    if (!bundle) {
      sym_lname_[&sym] = late.net;
    }
    result = lower_rvalue(expr);
    sym_lname_[&sym] = here;
    bundle_proc_writes_.insert(&sym);
  } else {
    const auto ti = tinfo(sym.getType());
    const auto settled = to_pattern(late.net, ti.bits, ti.is_signed);
    const auto value = builder_.create_lnast_tmp();
    builder_.create_assign_stmts(value, name);
    auto bits = late.bits;
    if (!nested) {
      Bit_ranges selected;
      selected.add(reach.lo, reach.hi);
      bits.keep(selected);
    }
    for (const auto& [lo, hi] : bits.at) {
      builder_.create_set_mask_stmts(value, extract_field(settled, lo, static_cast<int>(hi - lo)), std::to_string(lo), std::to_string(hi));
    }
    if (ti.is_signed) {
      builder_.create_assign_stmts(value, fit_wrap(value, ti.bits, true));
    }
    sym_lname_[&sym] = value;
    result = lower_rvalue(expr);
    sym_lname_[&sym] = name;
  }
  late_bits_.emplace(&sym, late);
  return result;
}

std::string Slang_context::lower_rvalue(const slang::ast::Expression& expr) {
  if (!late_bits_.empty()) {
    if (const auto reach = reach_of(expr)) {
      if (const auto late = late_bits_.find(reach->sym); late != late_bits_.end() && late->second.bits.overlaps(reach->lo, reach->hi)) {
        return read_late(expr, *reach);
      }
    }
  }
  // Provenance: a bare PACKAGE-parameter reference keeps its name (`pkg.PARAM`)
  // instead of folding to a literal — BEFORE the tier-1 fold that would erase it.
  if (auto pref = package_param_ref(expr)) {
    return *pref;
  }
  // Tier 1: compile-time constant (parameters, localparams, genvars, unrolled
  // loop variables, sized literals, $clog2/$bits/... system calls).
  bool may_fold = expr.kind != ExpressionKind::Assignment && expr.kind != ExpressionKind::LValueReference;
  if (may_fold && expr.kind == ExpressionKind::Call) {
    const auto& call = expr.as<slang::ast::CallExpression>();
    if (!call.isSystemCall()) {
      // Slang can produce a KNOWN result for a user function whose runtime
      // argument is X: every `if (X)` is untaken, so a trailing fallback
      // return wins. That is simulation evaluation, not a proof that the call
      // is constant. Minion's unreset scp_entry_q therefore folded
      // get_way_from_scp_dest(scp_entry_q) to 1. Only accept a user-call fold
      // when every actual is itself a fully known compile-time value; runtime
      // calls take the synthesizable inliner below.
      for (const auto* arg : call.arguments()) {
        Static_call_arg_scan scan;
        scan.ctx = &*eval_ctx_;
        arg->visit(scan);
        auto av = try_eval(*arg);
        if (!scan.all_static || !av || !av->isInteger() || av->integer().hasUnknown()) {
          may_fold = false;
          break;
        }
      }
    }
  }
  if (may_fold) {
    if (auto cv = try_eval(expr); cv && cv->isInteger()) {
      // Provenance: a CONST composite containing a package-param leaf (e.g.
      // `PKG_A + PKG_B`, `{5'b0, $unsigned(PKG_P)}`) skips the fold and lowers
      // structurally, so the recursion reaches the bare leaves where
      // package_param_ref keeps the names. Only when every dispatched
      // sub-lowering is supported (structural_preserve_ok) — a kind the
      // structural path cannot lower ($clog2, `**`, …) keeps the fold, and so
      // does any such sub-expression on its own recursion step.
      if (!(options_.preserve_param_provenance && contains_package_param(expr) && structural_preserve_ok(expr))) {
        return const_text(cv->integer());
      }
    }
  }

  // Static packed reads bind directly to their single-assignment bit wires.
  // Whole/dynamic reads use the one assembled vector, never an RMW snapshot.
  // A `.field` of a packed-ARRAY-of-struct net is such a static read too
  // (is_plain_scalar_net only rules out a struct ROOT), and it must not fall
  // back to the assembled vector: reassembling every bit is exactly the
  // whole-net self-dependency this representation exists to break.
  //
  // The pointer-spine test comes first on purpose: resolve_packed_lvalue
  // constant-EVALUATES every selector, and in a module that has one packed net
  // nearly every other select in the body would pay for that and then miss.
  if (!packed_wire_bits_.empty()
      && (expr.kind == ExpressionKind::ElementSelect || expr.kind == ExpressionKind::RangeSelect || expr.kind == ExpressionKind::MemberAccess)) {
    const auto* base = lhs_base_symbol(expr);
    auto it = base == nullptr ? packed_wire_bits_.end() : packed_wire_bits_.find(base);
    Packed_lv lv;
    // `dyn_off` cannot survive a static_only resolve today; assert it by
    // falling back rather than silently binding the wrong constant bits if
    // some future selector shape ever does reach here with one.
    if (it != packed_wire_bits_.end() && resolve_packed_lvalue(expr, lv, true) && lv.base == base && lv.dyn_off.empty() && lv.width > 0 && lv.const_off >= 0
        && lv.const_off + lv.width <= static_cast<int64_t>(it->second.size())) {
      std::vector<Lnast_builder::Concat_lane> lanes;
      for (int64_t bit = lv.width; bit-- > 0;) {
        lanes.push_back({it->second[lv.const_off + bit], 1});
      }
      auto value = lanes.size() == 1 ? lanes[0].value : builder_.create_concat_stmts(lanes);
      return fit_wrap(value, static_cast<int>(lv.width), lv.is_signed);
    }
  }

  switch (expr.kind) {
    case ExpressionKind::NamedValue       :
    case ExpressionKind::HierarchicalValue: {
      // A HierarchicalValue (e.g. `stage[i-1].acc` into a named generate block)
      // is, after unrolling/const-folding, just a ValueExpressionBase whose
      // .symbol slang already resolved to the target instance's member. Its
      // lname is cached (lname_of) at the prefix where the member was declared,
      // and Dep_collector records the cross-block read, so the dependency sort
      // emits the producing block first and the read is a plain wire. A read
      // into a child instance goes through read_xmr inside read_symbol.
      const auto& nv = expr.as<slang::ast::ValueExpressionBase>();
      return read_symbol(nv.symbol, expr.sourceRange);
    }
    case ExpressionKind::UnaryOp      : return lower_unary(expr.as<slang::ast::UnaryExpression>());
    case ExpressionKind::BinaryOp     : return lower_binary(expr.as<slang::ast::BinaryExpression>());
    case ExpressionKind::ConditionalOp: return lower_conditional_expr(expr.as<slang::ast::ConditionalExpression>());
    case ExpressionKind::Conversion   : {
      const auto& conv = expr.as<slang::ast::ConversionExpression>();
      const auto& from = *conv.operand().type;
      const auto& to = *conv.type;
      // A streaming concatenation is not an integral TYPE in slang's model, but
      // it lowers to a plain integral value here (`{<<8{x}}` is a byte swap of
      // x), so it must not be refused as a non-integral conversion.
      if (conv.operand().kind == ExpressionKind::Streaming) {
        const auto& sc = conv.operand().as<slang::ast::StreamingConcatenationExpression>();
        auto sv = lower_streaming(sc);
        auto ti = tinfo(to);
        return materialize_conversion(sv, static_cast<int>(sc.getBitstreamWidth()), false, ti.bits, ti.is_signed);
      }
      if (!bit_layout_type(to) || !bit_layout_type(from)) {
        emit_unsupported(expr.sourceRange, "unsupported-conversion", "only integral conversions are supported by --reader slang");
        return "0";
      }
      const Eval_once once(*this);
      auto v = two_state_value(conv.operand(), to, to_int_value(lower_rvalue(conv.operand())));
      auto fi = tinfo(from);
      auto ti = tinfo(to);
      return materialize_conversion(v, fi.bits, fi.is_signed, ti.bits, ti.is_signed, value_width(conv.operand()));
    }
    case ExpressionKind::Concatenation: return lower_concat(expr.as<slang::ast::ConcatenationExpression>());
    case ExpressionKind::Replication  : {
      const auto& rep = expr.as<slang::ast::ReplicationExpression>();
      auto count = try_eval_int(rep.count());
      if (!count || *count < 0) {
        emit_error(expr.sourceRange, "non-const-replication", "syntax", "replication count must be a compile-time constant");
        return "0";
      }
      auto oi = tinfo(*rep.concat().type);
      auto v = to_pattern(to_int_value(lower_rvalue(rep.concat())), oi.bits, oi.is_signed);
      if (*count == 0) {
        return "0";
      }
      // `{N{bit}}` is a ubiquitous mask idiom. Keep it as one constant-select
      // mux instead of N shifted copies joined by an OR tower. Besides being a
      // much smaller LNAST, this preserves the simple control/data split that
      // cprop and formal cone solvers exploit (Minion's divider uses several
      // 65/66-bit masks in one accumulator transition).
      if (oi.bits == 1 && *count > 1) {
        const int bits = static_cast<int>(*count);
        const auto out = fresh_local("rep");
        const auto cond = booleanize(v);  // materialize before the if node so it is in scope in the condition
        builder_.create_declare_stmts(out, "mut", int_max_str(bits, false), int_min_str(bits, false));
        builder_.create_assign_stmts(out, "0");
        auto if_nid = builder_.create_if_stmt(false);
        builder_.add_if_cond(if_nid, cond);
        auto then_stmts = builder_.add_if_stmts(if_nid);
        builder_.push_stmts(then_stmts);
        builder_.create_assign_stmts(out, Dlop::get_mask_value(bits)->to_pyrope());
        builder_.pop_stmts();
        return out;
      }
      std::vector<std::string> parts;
      for (int64_t i = 0; i < *count; ++i) {
        auto off = static_cast<int64_t>(oi.bits) * i;
        parts.emplace_back(off == 0 ? v : builder_.create_shl_stmts(v, std::to_string(off)));
      }
      return builder_.create_bit_or_stmts(parts);
    }
    case ExpressionKind::ElementSelect          :
    case ExpressionKind::RangeSelect            :
    case ExpressionKind::MemberAccess           : return lower_select(expr);
    case ExpressionKind::Call                   : return lower_call(expr.as<slang::ast::CallExpression>());
    case ExpressionKind::SimpleAssignmentPattern: return lower_assignment_pattern(expr, expr.as<slang::ast::SimpleAssignmentPatternExpression>().elements());
    case ExpressionKind::StructuredAssignmentPattern: {
      const auto& sap = expr.as<slang::ast::StructuredAssignmentPatternExpression>();
      // slang's forFixedArray fills elements() ASCENDING (range.lower() ->
      // range.upper()) while everything that consumes them — its own evalImpl's
      // SVInt::concat, and lower_assignment_pattern below — reads elements()[0]
      // as the MSB. The two only disagree when the elements DIFFER, i.e. when an
      // `index:` key is present on a descending array: slang folds
      // `logic [3:0][7:0] p = '{2: 8'hAA, default: '0}` to 0x0000_aa00, where
      // verilator and the LRM (p[2] is bits [23:16]) say 0x00aa_0000. Refuse that
      // shape instead of emitting the plausible-looking wrong bus — and refuse it
      // here rather than "correcting" the order, since slang const-folds the same
      // pattern in a localparam and the two spellings would then disagree.
      // `default:`/`type:`-only patterns make every element identical, so their
      // order cannot matter and they lower fine.
      if (!sap.indexSetters.empty()) {
        const auto& ct = expr.type->getCanonicalType();
        if (ct.hasFixedRange() && ct.getFixedRange().isDescending() && sap.elements().size() > 1) {
          emit_unsupported(expr.sourceRange, "unsupported-assignment-pattern",
                           "`index:` keys in a '{...} pattern over a descending packed array are not supported by --reader slang");
          return "0";
        }
      }
      return lower_assignment_pattern(expr, sap.elements());
    }
    case ExpressionKind::ReplicatedAssignmentPattern:
      return lower_assignment_pattern(expr, expr.as<slang::ast::ReplicatedAssignmentPatternExpression>().elements());
    case ExpressionKind::Inside: {
      const auto& in = expr.as<slang::ast::InsideExpression>();
      auto li = tinfo(*in.left().type);
      auto l = to_int_value(lower_rvalue(in.left()));
      std::string acc;
      const auto join = [&](const std::string& match) { acc = acc.empty() ? match : mark_bool(builder_.create_log_or_stmts(acc, match)); };
      for (const auto* item : in.rangeList()) {
        if (item->type->isUnpackedArray()) {
          // each of its elements is an item
          const auto* element = &item->type->getCanonicalType();
          while (element->isUnpackedArray()) {
            element = &element->getArrayElementType()->getCanonicalType();
          }
          if (!bit_layout_type(*item->type) || !element->isIntegral()) {
            emit_unsupported(item->sourceRange, "unsupported-inside-item", "an array of this type is not supported as an inside item by --reader slang");
            return "0";
          }
          const auto ei = tinfo(*element);
          const bool numbers = li.is_signed && ei.is_signed;
          const auto value = numbers ? l : to_pattern(l, li.bits, li.is_signed);
          if (const auto entries = try_eval(*item); entries && entries->isUnpacked() && entries->hasUnknown()) {
            // an unknown digit matches either value
            const std::function<void(const slang::ConstantValue&)> each = [&](const slang::ConstantValue& entry) {
              if (entry.isUnpacked()) {
                std::ranges::for_each(entry.elements(), each);
                return;
              }
              auto bits = entry.integer();
              auto si = li;
              if (numbers) {
                si.bits = std::max(li.bits, ei.bits);
                bits = bits.resize(static_cast<slang::bitwidth_t>(si.bits));
              }
              join(match_pattern(l, si, bit_pattern(bits, si.bits, Pattern_kind::inside), Pattern_kind::inside));
            };
            each(*entries);
            continue;
          }
          const auto all = to_pattern(to_int_value(lower_rvalue(*item)), tinfo(*item->type).bits, false);
          for (int64_t at = 0; at < tinfo(*item->type).bits; at += ei.bits) {
            const auto entry = extract_field(all, at, ei.bits);
            join(mark_bool(builder_.create_eq_stmts(value, numbers ? fit_wrap(entry, ei.bits, true) : entry)));
          }
          continue;
        }
        std::string match;
        if (item->kind == ExpressionKind::ValueRange) {
          const auto& vr = item->as<slang::ast::ValueRangeExpression>();
          auto lo = mark_bool(builder_.create_ge_stmts(l, to_int_value(lower_rvalue(vr.left()))));
          auto hi = mark_bool(builder_.create_le_stmts(l, to_int_value(lower_rvalue(vr.right()))));
          match = mark_bool(builder_.create_log_and_stmts(lo, hi));
        } else if (auto cv = try_eval(*item); cv && cv->isInteger() && cv->integer().hasUnknown()) {
          match = match_pattern(l, li, bit_pattern(cv->integer(), li.bits, Pattern_kind::inside), Pattern_kind::inside);
        } else if (!(cv && cv->isInteger()) && has_wildcard_digit(*item, Pattern_kind::inside)) {
          emit_unsupported(item->sourceRange, "case-nonconst-xz", "an inside item with x or z bits must be a constant expression for --reader slang",
                           "split the item: compare the runtime part with `==` and drop the wildcard bits");
          return "0";
        } else {
          match = mark_bool(builder_.create_eq_stmts(l, to_int_value(lower_rvalue(*item))));
        }
        join(match);
      }
      return acc.empty() ? std::string{"0"} : acc;
    }
    case ExpressionKind::LValueReference: {
      // compound assign / increment reads the in-flight assignment target
      if (!compound_read_.empty()) {
        return compound_read_;
      }
      emit_unsupported(expr.sourceRange, "lvalue-reference", "lvalue self-reference outside a compound assignment");
      return "0";
    }
    case ExpressionKind::StringLiteral: {
      const auto& sl = expr.as<slang::ast::StringLiteral>();
      const auto& iv = sl.getIntValue();
      if (iv.isInteger()) {
        return const_text(iv.integer());
      }
      emit_unsupported(expr.sourceRange, "unsupported-string", "string literals are only supported as packed integer values");
      return "0";
    }
    case ExpressionKind::Assignment:
      emit_unsupported(expr.sourceRange, "expression-assignment", "assignments inside expressions are not supported by --reader slang");
      return "0";
    case ExpressionKind::Streaming: return lower_streaming(expr.as<slang::ast::StreamingConcatenationExpression>());
    default                       : break;
  }

  // CIRCT-style default fallback: nothing slips through silently.
  emit_unsupported(expr.sourceRange, "unsupported-expression",
                   std::string("expression kind '") + std::string(slang::ast::toString(expr.kind)) + "' is not supported by --reader slang yet");
  return "0";
}

// Does the whole value of `sym`, as its memory keeps it, order the entries
// differently from the Verilog value? A flat bus is in Verilog order already.
bool Slang_context::entry_order_differs(const slang::ast::ValueSymbol& sym) const {
  const auto it = mem_info_.find(&sym);
  if (it == mem_info_.end() || flat_port_syms_.contains(&sym)) {
    return false;
  }
  const auto& mi = it->second;
  const bool one_way
      = mi.dims.empty() ? mi.descending : std::all_of(mi.dims.begin(), mi.dims.end(), [](const auto& d) { return d.descending || d.width == 1; });
  return !one_way && mi.size > 1;
}

// Entry k of a dimension is index `lower + k`, whichever way the range is
// declared, while a Verilog aggregate puts its leftmost element in the high
// bits. The two run in opposite directions along every ascending dimension, so
// one exchange turns either order into the other.
std::string Slang_context::exchange_entry_order(const Mem_info& mi, const std::string& whole) {
  const auto dims = mi.dims.empty() ? std::vector<Mem_info::Dim>{{mi.lower, mi.size, mi.descending}} : mi.dims;
  std::vector<Lnast_builder::Concat_lane> lanes;  // most significant first
  lanes.reserve(static_cast<size_t>(mi.size));
  const int bits = mi.elem_bits;
  const auto size = mi.size;  // the builder calls below can rehash mem_info_
  for (int64_t lane = size; lane-- > 0;) {
    int64_t rest = lane;
    int64_t stride = 1;
    int64_t entry = 0;
    for (auto d = dims.rbegin(); d != dims.rend(); ++d) {
      const int64_t digit = rest % d->width;
      entry += (d->descending ? digit : d->width - 1 - digit) * stride;
      rest /= d->width;
      stride *= d->width;
    }
    lanes.push_back({extract_field(whole, entry * bits, bits), bits});
  }
  return builder_.create_concat_stmts(lanes);
}

std::string Slang_context::read_symbol(const slang::ast::ValueSymbol& sym, slang::SourceRange range) {
  if (&interface_signal(sym) != &sym) {
    return read_symbol(interface_signal(sym), range);
  }
  if (auto xmr = read_xmr(sym, range)) {
    return *xmr;
  }
  if (interface_signals_.contains(&sym) && input_syms_.contains(&sym)) {
    return read_leaf(lname_of(sym));
  }

  if (auto it = blocking_values_.find(&sym); it != blocking_values_.end()) {
    if (!entry_order_differs(sym)) {
      return it->second;
    }
    const auto mi = mem_info_.at(&sym);
    return exchange_entry_order(mi, builder_.create_get_mask_stmts(it->second, "0", std::to_string(mi.size * mi.elem_bits)));
  }
  // Parameters / enum values / genvars should have folded in tier 1; if eval
  // failed (e.g. inside an uninstantiated context) report cleanly.
  if (sym.kind == slang::ast::SymbolKind::Parameter) {
    if (auto pref = package_symbol_ref(sym)) {
      return *pref;  // provenance: direct read_symbol callers bypass lower_rvalue's hook
    }
    const auto& cv = sym.as<slang::ast::ParameterSymbol>().getValue(range);
    if (cv.isInteger()) {
      return const_text(cv.integer());
    }
    // A flattened fixed array uses a packed bus in declaration order (the
    // rightmost element is the LSB). Parameter elements are compile-time
    // constants, including signed and unknown bits; runtime selection then
    // follows exactly the same path as any other flattened array read.
    if (cv.isUnpacked()) {
      std::vector<Lnast_builder::Concat_lane> lanes;
      std::function<bool(const slang::ConstantValue&)> append = [&](const auto& value) {
        if (value.isInteger()) {
          lanes.push_back({const_text(value.integer()), static_cast<int>(value.integer().getBitWidth())});
          return true;
        }
        if (!value.isUnpacked()) {
          return false;
        }
        for (const auto& element : value.elements()) {
          if (!append(element)) {
            return false;
          }
        }
        return true;
      };
      if (append(cv) && !lanes.empty()) {
        return builder_.create_concat_stmts(lanes);
      }
    }
    emit_error(range, "non-integer-parameter", "type", std::string("parameter '") + std::string(sym.name) + "' is not integral");
    return "0";
  }
  if (sym.kind == slang::ast::SymbolKind::EnumValue) {
    if (auto pref = package_symbol_ref(sym)) {
      return *pref;
    }
    const auto& cv = sym.as<slang::ast::EnumValueSymbol>().getValue(range);
    if (cv.isInteger()) {
      return const_text(cv.integer());
    }
  }
  // A scope `const` variable (`const T K = 2'b10;`) is not an elaboration
  // constant to slang. A package/unit one has no driver inside the module, so
  // without this every read became `?` (bind_const_variables reports one that
  // does not fold); a module one folds the same way.
  if (auto kv = const_variable_value(sym)) {
    return const_text(*kv);
  }

  // A whole read of a per-field bundle struct OR a per-element bundle array:
  // reconstruct the packed value from its leaves (field/element accesses are
  // intercepted before reaching here).
  if (is_scalar_struct_var(sym)) {
    return read_struct_whole(sym);
  }

  // M7: a whole read of a BUNDLE port (bare port in casts/compares/concat/
  // whole-copies/instance actuals) reassembles the flat value from the field
  // tuple_gets. MUST beat the input fast-path below — the bare port name is a
  // tuple, not an integer value.
  if (bundle_port_of(sym) != nullptr) {
    return read_bundle_port_whole(sym);
  }

  // Whole read of a per-field TUPLE memory (`meta_t x [N]` — detupled into
  // per-field arrays `x.field:[N]`): the flat base net does not exist, so
  // reassemble element-by-element, field-by-field, in Verilog order. Bounded so
  // a whole-read of a genuinely large memory does not explode into thousands of
  // nodes.
  if (auto mit = mem_info_.find(&sym);
      mit != mem_info_.end() && mit->second.is_tuple && !mit->second.fields.empty() && mit->second.size > 0 && mit->second.size <= 64) {
    const auto mi = mit->second;  // copy: builder calls below can rehash mem_info_
    auto base = lname_of(sym);
    std::vector<std::string> parts;
    for (int64_t e = 0; e < mi.size; ++e) {
      for (const auto& f : mi.fields) {
        auto d = to_pattern(to_int_value(emit_field_read_chain(base, std::to_string(e), f.name)), f.bits, f.is_signed);
        const int64_t off = e * mi.elem_bits + f.off;
        parts.push_back(off == 0 ? d : builder_.create_shl_stmts(d, std::to_string(off)));
      }
    }
    if (!parts.empty()) {
      auto whole = builder_.create_bit_or_stmts(parts);
      return entry_order_differs(sym) ? exchange_entry_order(mi, whole) : whole;
    }
  }

  auto name = lname_of(sym);

  // A whole read of a packed 2-D reg the reader keeps as a MEMORY (it is also
  // read at a runtime index) is its PACKED value in Verilog. Spell that out as
  // the whole bit view, so every consumer (and the Pyrope regenerated from this
  // unit, `q#[0..=N*W-1]`) sees one N*W-bit integer, never the array shape.
  if (packed_mem_regs_.contains(&sym)) {
    if (auto mit = mem_info_.find(&sym); mit != mem_info_.end() && mit->second.size > 0) {
      const auto mi = mit->second;
      auto whole = builder_.create_get_mask_stmts(name, "0", std::to_string(mi.size * mi.elem_bits));
      return entry_order_differs(sym) ? exchange_entry_order(mi, whole) : whole;
    }
  }

  if (!declared_.contains(&sym) && !input_syms_.contains(&sym) && !reg_syms_.contains(&sym) && !proc_blocking_written_.contains(&sym)) {
    declare_value_symbol(sym, /*force_reg=*/false);
  }
  if (entry_order_differs(sym)) {
    const auto mi = mem_info_.at(&sym);
    return exchange_entry_order(mi, builder_.create_get_mask_stmts(name, "0", std::to_string(mi.size * mi.elem_bits)));
  }
  if (input_syms_.contains(&sym) || reg_syms_.contains(&sym) || proc_blocking_written_.contains(&sym)) {
    return name;
  }

  // Drivers emit in dataflow dependency order (lower_members), so most reads are
  // plain. A combinational-cycle net is declared a `wire`: its reads
  // are position-independent, so a forward reference (a read before the driver
  // emits) binds to the resolved net — just read it by name. tolg wires the
  // net's single driver as a delay-free feedback edge (LEC-exact). Most such
  // "cycles" are false positives (e.g. a ready/valid handshake whose dataflow
  // loops through a submodule instance but is not a true comb loop); a real comb
  // loop surfaces as a tolg error.
  return name;
}

std::string Slang_context::booleanize(std::string v) {
  if (is_bool_value(v)) {
    return v;
  }
  // A condition must be a real LNAST bool. A raw 1-bit net read is already 0/1
  // but is still integer-typed, so it cannot be returned verbatim (typecheck
  // rejects an integer condition); `v != 0` yields the bool (and cprop folds
  // the compare away for a 1-bit operand).
  return mark_bool(builder_.create_ne_stmts(v, "0"));
}

std::string Slang_context::lower_unary(const slang::ast::UnaryExpression& expr) {
  const auto& operand = expr.operand();
  auto oi = tinfo(*operand.type);
  auto ti = tinfo(*expr.type);

  switch (expr.op) {
    case UnaryOperator::Plus : return lower_rvalue(operand);
    case UnaryOperator::Minus: {
      auto v = to_int_value(lower_rvalue(operand));
      auto neg = builder_.create_minus_stmts("0", v);
      // -x needs eff_width(x)+1 signed bits. Unsigned negation always wraps, so
      // only the signed case may skip.
      if (ti.is_signed) {
        if (auto w = value_width(operand); w && *w + 1 <= ti.bits) {
          return neg;
        }
      }
      return fit_wrap(neg, ti.bits, ti.is_signed);
    }
    case UnaryOperator::BitwiseNot: {
      // A signed `~` is -v-1, exact at any width once sign extension has run.
      // An unsigned one flips exactly the expression's CONTEXT width (`y8 = ~x1`
      // is 8'hFF for x1 == 0): the typed LNAST `~` states that width, so the
      // result never depends on how a later reader types `v` (user ruling 26
      // flips only an unsigned operand's OWN width).
      auto v = to_int_value(lower_rvalue(operand));
      return ti.is_signed ? builder_.create_bit_not_stmts(v) : builder_.create_bit_not_stmts(v, std::max(ti.bits, 1));
    }
    case UnaryOperator::LogicalNot: {
      auto v = lower_rvalue(operand);
      if (is_bool_value(v)) {
        return mark_bool(builder_.create_log_not_stmts(v));
      }
      return mark_bool(builder_.create_eq_stmts(v, "0"));
    }
    // Preserve the operand's declared width for bit reductions.
    case UnaryOperator::BitwiseOr :  // |v
    case UnaryOperator::BitwiseNor: {
      auto v = to_int_value(lower_rvalue(operand));
      return mark_bool(expr.op == UnaryOperator::BitwiseOr ? builder_.create_ne_stmts(v, "0") : builder_.create_eq_stmts(v, "0"));
    }
    case UnaryOperator::BitwiseAnd :  // &v
    case UnaryOperator::BitwiseNand: {
      auto v = to_pattern(to_int_value(lower_rvalue(operand)), oi.bits, oi.is_signed);
      auto all = mask_text(oi.bits);
      return mark_bool(expr.op == UnaryOperator::BitwiseAnd ? builder_.create_eq_stmts(v, all) : builder_.create_ne_stmts(v, all));
    }
    case UnaryOperator::BitwiseXor :
    case UnaryOperator::BitwiseXnor: {
      // An explicit window fixes the count even if the operand's range later
      // narrows. It also converts signed inputs to their finite bit pattern.
      auto v = builder_.create_get_mask_stmts(to_int_value(lower_rvalue(operand)), "0", std::to_string(oi.bits));
      auto parity = builder_.create_red_xor_stmts(v);
      if (expr.op == UnaryOperator::BitwiseXnor) {
        return mark_bool(builder_.create_eq_stmts(parity, "0"));
      }
      return parity;
    }
    case UnaryOperator::Preincrement :
    case UnaryOperator::Predecrement :
    case UnaryOperator::Postincrement:
    case UnaryOperator::Postdecrement: {
      // `x++`/`++x`/`x--`/`--x`: read-modify-write the target. Pre returns the
      // new value, post returns the snapshot of the old value (blocking semantics).
      const bool is_inc = expr.op == UnaryOperator::Preincrement || expr.op == UnaryOperator::Postincrement;
      const bool is_pre = expr.op == UnaryOperator::Preincrement || expr.op == UnaryOperator::Predecrement;
      auto cur = to_pattern(to_int_value(lower_rvalue(operand)), oi.bits, oi.is_signed);
      // post-inc/dec returns the OLD value, but the write below re-versions the
      // operand, so snapshot it into a fresh temp first (cprop folds the +0).
      std::string old_snap = is_pre ? std::string{} : builder_.create_plus_stmts(fit_wrap(cur, oi.bits, oi.is_signed), "0");
      auto nv = fit_wrap(is_inc ? builder_.create_plus_stmts(cur, "1") : builder_.create_minus_stmts(cur, "1"), oi.bits, oi.is_signed);
      // `x++`/`x--` is a BLOCKING write (LRM); set the flag so note_write does
      // not inherit a stale nonblocking style from a preceding `<=` and then
      // false-flag the variable as mixing assignment styles.
      current_assign_nonblocking_ = false;
      assign_to(operand, nv);
      return is_pre ? nv : old_snap;
    }
    default:
      emit_unsupported(expr.sourceRange, "unsupported-unary-op", std::format("unary operator #{} is not supported", static_cast<int>(expr.op)));
      return "0";
  }
}

// An upper bound on the magnitude of `e`, used to skip a truncation that cannot
// drop a bit.
//
// slang's getEffectiveWidth() is the WIDTH-TRUNCATION LINT's heuristic, NOT a
// value bound: BinaryExpression returns max(left, right) for Add/Subtract/
// Multiply, deliberately ignoring carry and product growth — and, for unsigned
// subtraction, the wrap that LNAST represents as a NEGATIVE unbounded integer.
// Trusting it to skip a mask silently keeps those bits: `logic [7:0] r = w + 1`
// with w == 8'hff must give 0, and slang answers max(8, 1) == 8 so the 32->8
// conversion looked lossless. The heuristic is unsound transitively too (an
// `(a+1) | b` reports max of its operands' equally-optimistic widths), so ask
// slang only about expressions whose effective width IS a bound: literals,
// whole-variable reads, selects/concatenations, and conversions of those.
std::optional<int> Slang_context::value_width(const slang::ast::Expression& e) {
  using slang::ast::ExpressionKind;
  switch (e.kind) {
    case ExpressionKind::IntegerLiteral   :
    case ExpressionKind::NamedValue       :
    case ExpressionKind::HierarchicalValue:
    case ExpressionKind::ElementSelect    :
    case ExpressionKind::RangeSelect      :
    case ExpressionKind::MemberAccess     :
    case ExpressionKind::Concatenation    :
    case ExpressionKind::Replication      : break;
    case ExpressionKind::Conversion       : {
      // slang reports the width of the operand for an implicit conversion, with
      // the heuristic above, so take the bound of the operand from here: an
      // arithmetic source is still rejected.
      const auto& conv = e.as<slang::ast::ConversionExpression>();
      const auto& operand = conv.operand();
      auto bound = value_width(operand);
      if (!bound) {
        return std::nullopt;
      }
      const auto width = static_cast<int>(e.type->getBitWidth());
      // A negative value read as unsigned has its top bits set: `cnt + M` with
      // `localparam int M = -1` adds 2^32-1, not the one bit that holds a -1. A
      // constant that is not negative keeps its width.
      if (operand.type->isSigned() && !e.type->isSigned()) {
        const auto constant = try_eval(operand);
        if (!constant || !constant->isInteger() || constant->integer().isNegative()) {
          const bool zero_extends = conv.conversionKind == slang::ast::ConversionKind::Propagated;
          bound = zero_extends ? static_cast<int>(operand.type->getBitWidth()) : width;
        }
      }
      return conv.isImplicit() ? std::min(*bound, width) : width;
    }
    default: return std::nullopt;
  }
  if (auto w = e.getEffectiveWidth()) {
    return static_cast<int>(*w);
  }
  return std::nullopt;
}

std::string Slang_context::lower_binary(const slang::ast::BinaryExpression& expr) {
  std::optional<Eval_once> once;
  if (expr.op == BinaryOperator::CaseEquality || expr.op == BinaryOperator::CaseInequality) {
    once.emplace(static_cast<Slang_module_state&>(*this));
  }
  const auto& le = expr.left();
  const auto& re = expr.right();
  auto ti = tinfo(*expr.type);
  auto li = tinfo(*le.type);
  auto ri = tinfo(*re.type);

  // Logical ops booleanize their self-determined operands.
  switch (expr.op) {
    case BinaryOperator::LogicalAnd        : return mark_bool(builder_.create_log_and_stmts(booleanize(lower_rvalue(le)), booleanize(lower_rvalue(re))));
    case BinaryOperator::LogicalOr         : return mark_bool(builder_.create_log_or_stmts(booleanize(lower_rvalue(le)), booleanize(lower_rvalue(re))));
    case BinaryOperator::LogicalImplication: {
      auto a = booleanize(lower_rvalue(le));
      auto b = booleanize(lower_rvalue(re));
      return mark_bool(builder_.create_log_or_stmts(mark_bool(builder_.create_log_not_stmts(a)), b));
    }
    case BinaryOperator::LogicalEquivalence: {
      auto a = booleanize(lower_rvalue(le));
      auto b = booleanize(lower_rvalue(re));
      return mark_bool(builder_.create_eq_stmts(a, b));
    }
    default: break;
  }

  auto lhs = lower_rvalue(le);
  auto rhs = lower_rvalue(re);

  // Comparisons accept same-kind operands; everything else is integer-only.
  switch (expr.op) {
    case BinaryOperator::Equality    :
    case BinaryOperator::Inequality  :
    case BinaryOperator::CaseEquality:
    case BinaryOperator::CaseInequality:
      if (is_bool_value(lhs) != is_bool_value(rhs)) {
        lhs = to_int_value(lhs);
        rhs = to_int_value(rhs);
      }
      break;
    default: lhs = to_int_value(lhs); rhs = to_int_value(rhs);
  }

  switch (expr.op) {
    case BinaryOperator::Add: {
      // a + b needs max(eff_width)+1 bits; skip the overflow wrap when slang
      // proves that fits the result type (operands were context-widened to the
      // result, so the only headroom is their value widths).
      auto sum = builder_.create_plus_stmts(lhs, rhs);
      if (auto wl = value_width(le), wr = value_width(re); wl && wr && std::max(*wl, *wr) + 1 <= ti.bits) {
        return sum;
      }
      return fit_wrap(sum, ti.bits, ti.is_signed);
    }
    case BinaryOperator::Subtract: {
      // Signed a - b fits when max(eff_width)+1 <= bits. UNSIGNED a - b can
      // underflow to a negative value that must wrap, so only the signed case skips.
      auto diff = builder_.create_minus_stmts(lhs, rhs);
      if (ti.is_signed) {
        if (auto wl = value_width(le), wr = value_width(re); wl && wr && std::max(*wl, *wr) + 1 <= ti.bits) {
          return diff;
        }
      }
      return fit_wrap(diff, ti.bits, ti.is_signed);
    }
    case BinaryOperator::Multiply: {
      // a * b needs eff_width(a)+eff_width(b) bits; skip the wrap when that fits.
      auto prod = builder_.create_mult_stmts(lhs, rhs);
      if (auto wl = value_width(le), wr = value_width(re); wl && wr && *wl + *wr <= ti.bits) {
        return prod;
      }
      return fit_wrap(prod, ti.bits, ti.is_signed);
    }
    case BinaryOperator::Divide:
      if (ti.is_signed) {
        return fit_wrap(builder_.create_div_stmts(lhs, rhs), ti.bits, ti.is_signed);
      }
      return builder_.create_div_stmts(lhs, rhs);
    case BinaryOperator::Mod:
      // Emit the REAL `mod` node. The old expansion `a - (a/b)*b` was
      // arithmetically right but destroyed the one thing bitwidth needs: with
      // `a` and `a/b` as independent intervals the correlation between them is
      // unrecoverable, so `(sel+1) % 4` came out [-15,4] instead of [0,3] and
      // check_index_nonneg rejected a legal design (tests/equiv/
      // negative_array_index). Lnast_range::mod() gives the exact range
      // directly. No fit_wrap: |a%b| < |b|, so the result always fits.
      return builder_.create_mod_stmts(lhs, rhs);
    // Bitwise results have slang's exact self-determined width. LNAST integers
    // are otherwise unbounded, so a mask such as `{66{en}} & x` can retain the
    // unsigned sign slot as a 67th value bit and later violate a Concat lane's
    // declared 66-bit window. Materialize the language precision boundary here,
    // just as arithmetic overflow paths do above.
    case BinaryOperator::BinaryAnd : return fit_wrap(builder_.create_bit_and_stmts(lhs, rhs), ti.bits, ti.is_signed);
    case BinaryOperator::BinaryOr  : return fit_wrap(builder_.create_bit_or_stmts({lhs, rhs}), ti.bits, ti.is_signed);
    case BinaryOperator::BinaryXor : return fit_wrap(builder_.create_bit_xor_stmts(lhs, rhs), ti.bits, ti.is_signed);
    case BinaryOperator::BinaryXnor: {
      // Same split as a unary `~`: the unsigned form flips the context width.
      auto x = builder_.create_bit_xor_stmts(lhs, rhs);
      return ti.is_signed ? builder_.create_bit_not_stmts(x) : builder_.create_bit_not_stmts(x, std::max(ti.bits, 1));
    }
    case BinaryOperator::Equality      : return mark_bool(builder_.create_eq_stmts(lhs, rhs));
    case BinaryOperator::Inequality    : return mark_bool(builder_.create_ne_stmts(lhs, rhs));
    case BinaryOperator::CaseEquality  :
    case BinaryOperator::CaseInequality: {
      const bool eq = expr.op == BinaryOperator::CaseEquality;
      if (auto cv = try_eval(expr); cv && cv->isInteger() && !cv->integer().hasUnknown()) {
        return mark_bool(builder_.create_ne_stmts(cv->isTrue() ? "1" : "0", "0"));  // both sides constant
      }
      if (auto released = lower_released_equality(expr, lhs, rhs)) {
        return *released;
      }
      // Two-state signals never hold X/Z, so they never match a constant with
      // X/Z bits: `a === 'x` is false, `a !== 'x` is true. Lowering the X as 0
      // would check a different property.
      auto has_xz = [&](const slang::ast::Expression& e) {
        auto c = try_eval(e);
        return c && c->isInteger() && c->integer().hasUnknown();
      };
      if (has_xz(le) || has_xz(re)) {
        return mark_bool(builder_.create_ne_stmts(eq ? "0" : "1", "0"));  // constant; cprop folds it
      }
      emit_warning(expr.sourceRange, "case-eq-two-state", "unsupported", eq ? "=== is lowered as == (two-state)" : "!== is lowered as != (two-state)");
      return mark_bool(eq ? builder_.create_eq_stmts(lhs, rhs) : builder_.create_ne_stmts(lhs, rhs));
    }
    case BinaryOperator::GreaterThan        : return mark_bool(builder_.create_gt_stmts(lhs, rhs));
    case BinaryOperator::GreaterThanEqual   : return mark_bool(builder_.create_ge_stmts(lhs, rhs));
    case BinaryOperator::LessThan           : return mark_bool(builder_.create_lt_stmts(lhs, rhs));
    case BinaryOperator::LessThanEqual      : return mark_bool(builder_.create_le_stmts(lhs, rhs));
    case BinaryOperator::LogicalShiftLeft   :
    case BinaryOperator::ArithmeticShiftLeft: {
      auto amount = to_pattern(rhs, ri.bits, ri.is_signed);  // shift amounts are unsigned
      auto shifted = builder_.create_shl_stmts(lhs, amount);
      // A CONSTANT left shift grows by exactly the shift amount; skip the wrap
      // when eff_width(lhs)+amount fits. A runtime amount keeps the wrap.
      if (auto wl = value_width(le); wl) {
        if (auto s = try_eval_int(re); s && *s >= 0 && *wl + static_cast<int>(*s) <= ti.bits) {
          return shifted;
        }
      }
      return fit_wrap(shifted, ti.bits, ti.is_signed);
    }
    case BinaryOperator::LogicalShiftRight: {
      auto amount = to_pattern(rhs, ri.bits, ri.is_signed);
      auto p = to_pattern(lhs, li.bits, li.is_signed);
      auto r = builder_.create_sra_stmts(p, amount);
      // k>=1 clears the sign position so the sext is an identity then; it only
      // reinterprets the k==0 passthrough of a signed lhs.
      return ti.is_signed ? builder_.create_sext_stmts(r, std::to_string(ti.bits - 1)) : r;
    }
    case BinaryOperator::ArithmeticShiftRight: {
      auto amount = to_pattern(rhs, ri.bits, ri.is_signed);
      if (li.is_signed) {
        return builder_.create_sra_stmts(lhs, amount);  // arithmetic on the signed value, stays in range
      }
      return builder_.create_sra_stmts(lhs, amount);  // unsigned >>> == >>
    }
    case BinaryOperator::Power:
      // CVA6 uses `2 ** cfg_field` inside functions whose config-struct
      // argument is bound to a constant only after the function is inlined.
      // Preserve that dependency for uPass instead of demanding that slang
      // fold it locally. For a power-of-two base this is exactly a shift; the
      // ordinary width/sign materialization below keeps SystemVerilog's result
      // type. Other non-constant bases still need a real exponentiation op.
      if (auto base = try_eval_int(le); base && *base == 2) {
        auto amount = to_pattern(rhs, ri.bits, ri.is_signed);
        return fit_wrap(builder_.create_shl_stmts("1", amount), ti.bits, ti.is_signed);
      }
      // A runtime base with a small constant exponent is repeated
      // multiplication in the result's context width (x ** 0 is 1, also 0 ** 0).
      if (auto e = try_eval_int(re); e && *e >= 0 && *e <= 64) {
        if (*e == 0) {
          return fit_wrap("1", ti.bits, ti.is_signed);  // 1 in a 1-bit signed context is -1, as Icarus prints it
        }
        auto acc = lhs;
        for (int64_t i = 1; i < *e; ++i) {
          acc = fit_wrap(builder_.create_mult_stmts(acc, lhs), ti.bits, ti.is_signed);
        }
        return fit_wrap(acc, ti.bits, ti.is_signed);
      }
      emit_unsupported(expr.sourceRange, "unsupported-power", "only constant powers or deferred `2 ** n` are supported by --reader slang");
      return "0";
    case BinaryOperator::WildcardEquality  :
    case BinaryOperator::WildcardInequality: {
      auto cv = try_eval(re);
      if (cv && cv->isInteger()) {
        auto m = match_pattern(lhs, li, bit_pattern(cv->integer(), li.bits, Pattern_kind::inside), Pattern_kind::inside);
        return expr.op == BinaryOperator::WildcardEquality ? m : mark_bool(builder_.create_log_not_stmts(m));
      }
      emit_unsupported(expr.sourceRange, "unsupported-wildcard-eq", "==?/!=? needs a constant pattern");
      return "0";
    }
    default:
      emit_unsupported(expr.sourceRange, "unsupported-binary-op",
                       std::string("binary operator '") + std::string(slang::ast::toString(expr.op)) + "' is not supported");
      return "0";
  }
}

std::optional<bool> Slang_context::const_condition(const slang::ast::ConditionalExpression& expr) {
  bool taken = true;
  for (const auto& c : expr.conditions) {
    if (c.pattern != nullptr) {
      return std::nullopt;
    }
    const auto value = try_eval(*c.expr);
    if (!value || !value->isInteger() || value->integer().hasUnknown()) {
      return std::nullopt;
    }
    taken &= value->isTrue();
  }
  return taken;
}

std::string Slang_context::lower_condition(const slang::ast::ConditionalExpression& expr) {
  if (memo_ != nullptr) {
    if (const auto it = memo_->conditions.find(&expr); it != memo_->conditions.end()) {
      return it->second;
    }
  }
  std::string cond;
  for (const auto& c : expr.conditions) {
    auto v = booleanize(lower_rvalue(*c.expr));
    cond = cond.empty() ? v : builder_.create_log_and_stmts(cond, v);
  }
  if (memo_ != nullptr) {
    memo_->conditions.emplace(&expr, cond);
  }
  return cond;
}

std::string Slang_context::emit_mux(const std::string& cond, const std::string& a, const std::string& b, int bits, bool is_signed) {
  // a fresh non-`___` local: the `___` namespace is single-write SSA, and
  // this temp is written more than once.
  auto tmp = fresh_local("mux");
  // Type the temp to the expression's width.  The DIRECT slang->lg path infers
  // this fine from the fit_wrap'd arm seed, but the v2prp round-trip re-emits
  // the arms as bare integer literals (sizes lost), so an UNTYPED `mut` temp
  // makes the re-compile re-infer a signed minimal width and sign-extend the
  // values through a chained mux (the CLZ priority-encoder class: io_out[0]
  // proved but the upper bits diverged).  A typed temp pins the width/sign.
  if (bits > 0) {
    builder_.create_declare_stmts(tmp, "mut", int_max_str(bits, is_signed), int_min_str(bits, is_signed));
  } else {
    builder_.create_declare_stmts(tmp, "mut", "", "");  // rangeless: arms may carry x
  }
  builder_.create_assign_stmts(tmp, b);  // else value seeds the width

  auto if_nid = builder_.create_if_stmt(false);
  builder_.add_if_cond(if_nid, cond);
  auto then_stmts = builder_.add_if_stmts(if_nid);
  builder_.push_stmts(then_stmts);
  builder_.create_assign_stmts(tmp, a);
  builder_.pop_stmts();

  return tmp;
}

std::string Slang_context::lower_conditional_expr(const slang::ast::ConditionalExpression& expr) {
  // As with a procedural if, an elaboration-time condition selects one arm.
  // Lowering a dead arm can create invalid bit ranges (parameterized TLBs use
  // negative indices only in configurations where that arm is absent).
  const auto ti = tinfo(*expr.type);
  if (const auto taken = const_condition(expr)) {
    return fit_wrap(to_int_value(lower_rvalue(*taken ? expr.left() : expr.right())), ti.bits, ti.is_signed);
  }
  for (const auto& c : expr.conditions) {
    if (c.pattern != nullptr) {
      emit_unsupported(expr.sourceRange, "unsupported-pattern", "pattern matching in ?: is not supported");
      return "0";
    }
  }
  const auto cond = lower_condition(expr);

  // Hoist both arm values above the if (hardware evaluates both anyway) and
  // fit them to the expression type: the merge mux's width comes from the
  // variable's first store, so the seed must already be type-wide.
  auto a = fit_wrap(to_int_value(lower_rvalue(expr.left())), ti.bits, ti.is_signed);
  auto b = fit_wrap(to_int_value(lower_rvalue(expr.right())), ti.bits, ti.is_signed);
  return emit_mux(cond, a, b, ti.bits, ti.is_signed);
}

std::string Slang_context::lower_assignment_pattern(const slang::ast::Expression& expr, std::span<const slang::ast::Expression* const> elems) {
  // `T'{...}` for a packed (integral) struct/array: slang resolves `elements()`
  // positionally MSB-first, so the value is just the fields concatenated — same
  // bit layout as a `{...}` concat of those fields. Unpacked targets (memories /
  // unpacked-array vars) are a different lowering and stay unsupported here.
  //
  // Do NOT re-derive `elements()` from a structured pattern's member/type/default
  // setters: slang's forStruct/forFixedArray already walk the fields (declaration
  // order) or the indices and call matchElementValue for every one that no
  // `name:`/`index:` key covered, which (a) applies the LAST matching `type:` key,
  // per the LRM, and (b) re-BINDS the `default:` SYNTAX at the field type. That
  // re-bind is the whole point: substituting the raw default expression makes each
  // unset field contribute the default's self-determined width instead of its own
  // (`cause_t'{cause: c, interrupt_x: i, default: '0}` then advances the offset by
  // 1, not 58, and lands interrupt_x at bit 6 instead of 63 — silently wrong), and
  // it drops packed-array patterns, which have no fields at all.
  if (!bit_layout_type(*expr.type)) {
    emit_unsupported(expr.sourceRange, "unsupported-assignment-pattern",
                     "only packed (integral) '{...} assignment patterns are supported by --reader slang yet");
    return "0";
  }
  std::vector<std::string> parts;
  int64_t offset = 0;
  for (auto it = elems.rbegin(); it != elems.rend(); ++it) {  // LSB-first accumulation
    const auto& e = **it;
    auto oi = tinfo(*e.type);
    auto v = to_pattern(to_int_value(lower_rvalue(e)), oi.bits, oi.is_signed);
    parts.emplace_back(offset == 0 ? v : builder_.create_shl_stmts(v, std::to_string(offset)));
    offset += oi.bits;
  }
  if (parts.empty()) {
    return "0";
  }
  return builder_.create_bit_or_stmts(parts);
}

// `{<<N{x}}` / `{>>N{x}}` — the streaming (bit/byte reversal) operator.
//
// The value is sliced into N-bit blocks and, for `<<`, the block ORDER is
// reversed: `{<<8{x[31:0]}}` is a byte swap, which is how CVA6's load_unit /
// store_unit implement big-endian access. `>>` (and a slice size of 0, which is
// slang's spelling for a plain left-to-right stream) keeps the order, so the
// value passes through unchanged.
//
// Only the FIXED-SIZE, whole-block case is lowered. A width that is not a
// multiple of the slice size leaves a short block whose placement is easy to
// get subtly wrong, and a dynamically sized stream has no static width at all:
// both are refused rather than lowered into a plausible-looking swap.
std::string Slang_context::lower_streaming(const slang::ast::StreamingConcatenationExpression& expr) {
  if (!expr.isFixedSize()) {
    emit_unsupported(expr.sourceRange, "unsupported-streaming", "dynamically sized streaming concatenation is not supported by --reader slang");
    return "0";
  }
  const auto streams = expr.streams();
  if (streams.size() != 1 || streams[0].withExpr != nullptr) {
    emit_unsupported(expr.sourceRange, "unsupported-streaming", "only a single-operand streaming concatenation without `with` is supported by --reader slang");
    return "0";
  }

  const auto width = static_cast<int>(expr.getBitstreamWidth());
  const auto slice = static_cast<int>(expr.getSliceSize());
  const auto& oper = *streams[0].operand;
  auto val = to_int_value(lower_rvalue(oper));

  // slice 0 == left-to-right: the bits keep their order, so this is the value.
  if (slice <= 0 || slice >= width) {
    return val;
  }
  if (width % slice != 0) {
    emit_unsupported(expr.sourceRange, "unsupported-streaming",
                     std::format("streaming width {} is not a multiple of the slice size {} — the short block's "
                                 "placement is not supported by --reader slang",
                                 width, slice));
    return "0";
  }

  // Reverse the blocks: block i of the source lands at position (n-1-i).
  const int nblocks = width / slice;
  std::vector<std::string> parts;
  parts.reserve(static_cast<size_t>(nblocks));
  for (int i = 0; i < nblocks; ++i) {
    // shift-then-mask rather than get_mask: `#[...]` right-aligns what it
    // extracts, so masking in place and shifting down would shift twice.
    const int lo = i * slice;
    auto down = lo == 0 ? val : builder_.create_sra_stmts(val, std::to_string(lo));
    auto blk = builder_.create_bit_and_stmts(down, std::format("0x{:x}", (1ULL << slice) - 1));
    const int dest = (nblocks - 1 - i) * slice;
    parts.emplace_back(dest == 0 ? blk : builder_.create_shl_stmts(blk, std::to_string(dest)));
  }
  return builder_.create_bit_or_stmts(parts);
}

// `{a, b, c}` — the FIRST operand is the MSB lane, which is exactly the LNAST
// `concat` node's own order, so the operands pass straight through in source
// order and the node carries the whole bus as ONE n-ary statement.
//
// This used to be a shift+or tower whose per-lane offset was accumulated here.
// One habit of that spelling does NOT survive the move: a zero lane may not be
// DROPPED. The tower computed every offset independently, so skipping
// `{2'b0, x}`'s zero cost nothing; the concat node derives each lane's offset
// from the widths of the lanes BELOW it, so a dropped lane slides every lane
// above it down two bits.
//
// The widths themselves are the easy half here — `tinfo(*e.type).bits` is the
// operand's self-determined width, which IS the window — so slang binds every
// lane width at creation and nothing downstream has to infer one. That is also
// why a constant lane needs no special handling: the width rides in its own
// operand, so `2'b0` may stay the plain value `0` without the literal's
// spelling having to encode a width.
// A constant bit WINDOW of a named root, normalized to (identity key, 0-based
// low bit from the root's LSB, width). The select math mirrors lower_select's
// `normalize` exactly — a declared range may be ascending or descending and
// need not start at 0, and a packed-array element carries a stride.
//
// The KEY is a semantic identity, not an AST identity: the `x` inside `{32{x[31]}}`
// and the `x` in the lane below it are distinct AST nodes reading the same
// storage, and only the resolved symbol (plus, for a packed struct, the field
// path) can say so. A field path re-bases the window on the FIELD, which is how
// the reader lowers it (an independent leaf net) — so `io.x[31]` and `io.x`
// share a key while `io[63]` and `io.x` deliberately do not.
//
// nullopt for anything not pinned to a constant offset over integral
// fixed-range storage: a dynamic index, an unpacked/memory-ized base, an
// arithmetic or literal root, a select-under-field. Callers treat that as "the
// two windows may or may not overlap", i.e. refuse.
std::optional<Slang_context::Bit_window> Slang_context::const_bit_window(const slang::ast::Expression& e) {
  const auto ti = tinfo(*e.type);
  if (ti.bits <= 0) {
    return std::nullopt;
  }
  Bit_window w;
  w.bits = ti.bits;

  const slang::ast::Expression* cur = &e;
  while (cur->kind == ExpressionKind::ElementSelect || cur->kind == ExpressionKind::RangeSelect) {
    const auto& base = cur->kind == ExpressionKind::ElementSelect ? cur->as<slang::ast::ElementSelectExpression>().value()
                                                                  : cur->as<slang::ast::RangeSelectExpression>().value();
    const auto& base_ty = base.type->getCanonicalType();
    if (!base_ty.isIntegral() || !base_ty.hasFixedRange()) {
      return std::nullopt;  // unpacked / memory-ized base: a different read path
    }
    const auto range = base_ty.getFixedRange();
    const auto stride = base_ty.isPackedArray() ? static_cast<int64_t>(base_ty.getArrayElementType()->getBitWidth()) : 1;
    int64_t elem_lo = 0;  // bottom of the window, 0-based in ELEMENTS from the LSB end
    if (stride <= 0) {
      return std::nullopt;
    }
    // (width_down, width_up): elements the index is above / below, so one
    // formula covers `[i]`, `[hi:lo]`, `[i +: W]` and `[i -: W]`.
    int64_t width_down = 1;
    int64_t width_up = 1;
    const slang::ast::Expression* idx = nullptr;
    if (cur->kind == ExpressionKind::ElementSelect) {
      idx = &cur->as<slang::ast::ElementSelectExpression>().selector();
    } else {
      const auto& rs = cur->as<slang::ast::RangeSelectExpression>();
      const auto kind = rs.getSelectionKind();
      // Element count of THIS slice — `tinfo(*cur->type)`, not the accumulated
      // `w.bits` (the outermost expression's width, which only coincides on the
      // first peel). SV forbids selecting after a range select, so today the
      // two are always equal here; do not make this depend on that.
      const auto elems = static_cast<int64_t>(tinfo(*cur->type).bits) / stride;
      if (kind == slang::ast::RangeSelectionKind::Simple) {
        auto l = try_eval_int(rs.left());
        auto r = try_eval_int(rs.right());
        if (!l || !r) {
          return std::nullopt;
        }
        elem_lo = range.isDescending() ? std::min(*l, *r) - range.lower() : range.upper() - std::max(*l, *r);
      } else if (kind == slang::ast::RangeSelectionKind::IndexedUp) {
        idx = &rs.left();
        width_up = elems;
      } else {
        idx = &rs.left();
        width_down = elems;
      }
    }
    if (idx != nullptr) {
      auto ci = try_eval_int(*idx);
      if (!ci) {
        return std::nullopt;  // dynamic select: no constant window
      }
      elem_lo = range.isDescending() ? (*ci - range.lower() - (width_down - 1)) : (range.upper() - *ci - (width_up - 1));
    }
    if (elem_lo < 0) {
      return std::nullopt;
    }
    w.lo += elem_lo * stride;
    cur = &base;
  }

  const auto& root = *cur;
  const auto ri = tinfo(*root.type);
  if (ri.bits <= 0 || w.lo + w.bits > ri.bits) {
    return std::nullopt;  // an out-of-range select is diagnosed on the normal path
  }

  std::vector<std::string_view> fields;  // innermost-last; reversed into the key
  while (cur->kind == ExpressionKind::MemberAccess) {
    const auto& ma = cur->as<slang::ast::MemberAccessExpression>();
    if (ma.member.kind != slang::ast::SymbolKind::Field || !bit_layout_type(*ma.value().type)) {
      return std::nullopt;
    }
    fields.push_back(ma.member.name);
    cur = &ma.value();
  }
  // NamedValue only. A HIERARCHICAL reference resolves to a ValueSymbol in an
  // InstanceBodySymbol, and slang shares one body across instances with the
  // same parameterization — so two refs down DIFFERENT instance paths could
  // share a symbol pointer, i.e. a key that lies. The whole soundness argument
  // is "same key ⇒ same storage"; nothing may weaken it. Measured cost of
  // refusing: zero (dino, cva6 and minion have no hierarchical-ref sign
  // extension), and a miss only means the generic concat path runs.
  if (cur->kind != ExpressionKind::NamedValue) {
    return std::nullopt;
  }
  const auto& sym = cur->as<slang::ast::NamedValueExpression>().symbol;
  w.key = absl::StrCat("#", absl::Hex(reinterpret_cast<uintptr_t>(&sym)));  // NOLINT(performance-no-int-to-ptr)
  for (auto it = fields.rbegin(); it != fields.rend(); ++it) {
    absl::StrAppend(&w.key, ".", *it);
  }
  return w;
}

// `{{N{v[msb]}}, v}` / `{{N{v[msb]}}, v[msb:lo]}` / `{{N{v[msb]}}, v[msb:lo], w}`
// is how firtool (and hand-written RTL) spells a sign extension: replicate the
// top bit of the lanes below, N times, above them. That is exactly LNAST's
// `sext`, so emit one instead of lowering the replication — which would
// otherwise cost a bit-extract plus an N-bit broadcast (a select mux, or an
// OR tower of N shifted copies) plus a shift and an OR, all to recompute a bit
// the value below already carries.
//
// Soundness: the replicated bit has to be the MSB of the lane DIRECTLY below the
// replication, which (lanes being packed MSB-first) is the MSB of all the lanes
// below it taken together. Both sides are resolved to constant windows over the
// same storage, so a replicated bit of some OTHER net — `{{32{ready}}, data}`,
// a mask idiom, not a sign extension — can never match. Returns "" (having
// emitted nothing) for every shape it does not recognize.
std::string Slang_context::lower_concat_sext(const slang::ast::ConcatenationExpression& expr) {
  auto ops = expr.operands();
  if (ops.size() < 2 || ops[0]->kind != ExpressionKind::Replication) {
    return "";
  }
  const auto& rep = ops[0]->as<slang::ast::ReplicationExpression>();
  auto count = try_eval_int(rep.count());
  if (!count || *count < 1) {
    return "";
  }
  // `{N{b}}` models its operand as a one-element concatenation; unwrap it so the
  // window below sees the bit expression itself.
  const slang::ast::Expression* bit = &rep.concat();
  if (bit->kind == ExpressionKind::Concatenation) {
    auto inner = bit->as<slang::ast::ConcatenationExpression>().operands();
    if (inner.size() != 1) {
      return "";
    }
    bit = inner[0];
  }
  if (tinfo(*bit->type).bits != 1) {
    return "";  // a multi-bit replication is not a sign extension
  }

  auto sign_w = const_bit_window(*bit);
  auto top_w = const_bit_window(*ops[1]);
  if (!sign_w || !top_w || sign_w->key != top_w->key || sign_w->lo != top_w->lo + top_w->bits - 1) {
    return "";
  }

  int64_t low_bits = 0;
  for (size_t i = 1; i < ops.size(); ++i) {
    auto oi = tinfo(*ops[i]->type);
    if (oi.bits <= 0) {
      return "";
    }
    low_bits += oi.bits;
  }
  const auto total_bits = *count + low_bits;
  if (total_bits != tinfo(*expr.type).bits) {
    return "";  // the concat's own width disagrees: leave the generic path alone
  }

  // Committed: from here on nothing may fail, because lowering emits.
  std::vector<Lnast_builder::Concat_lane> lanes;
  lanes.reserve(ops.size() - 1);
  for (size_t i = 1; i < ops.size(); ++i) {
    const auto& e = *ops[i];
    auto oi = tinfo(*e.type);
    lanes.push_back({fit_wrap(to_int_value(lower_rvalue(e)), oi.bits, oi.is_signed), oi.bits});
  }
  // A single SIGNED lane needs no sext node: fit_wrap already restored its
  // top-bit interpretation, which IS the sign extension.
  std::string low = lanes.size() == 1 ? lanes[0].value : builder_.create_concat_stmts(lanes);
  if (lanes.size() != 1 || !tinfo(*ops[1]->type).is_signed) {
    low = builder_.create_sext_stmts(low, std::to_string(low_bits - 1));
  }
  return trunc_to(low, static_cast<int>(total_bits));
}

std::string Slang_context::lower_concat(const slang::ast::ConcatenationExpression& expr) {
  auto ops = expr.operands();

  if (auto sx = lower_concat_sext(expr); !sx.empty()) {
    return sx;
  }

  std::vector<Lnast_builder::Concat_lane> lanes;
  lanes.reserve(ops.size());

  for (const auto* op : ops) {
    const auto& e = *op;
    // A zero-count replication contributes no bits, including when wrapped
    // in another concatenation. tinfo intentionally clamps nonnumeric/zero
    // widths to one, so discard this legal empty SV lane before that mapping.
    if (e.type->getBitWidth() == 0) {
      continue;
    }
    auto oi = tinfo(*e.type);
    // A Concat lane is an IR precision boundary: its driver must already fit
    // the source operand's self-determined window. `fit_wrap` both truncates an
    // unsigned/unbounded expression and restores a signed operand's top-bit
    // interpretation, yielding exactly the two's-complement window SV packs.
    lanes.push_back({fit_wrap(to_int_value(lower_rvalue(e)), oi.bits, oi.is_signed), oi.bits});
  }

  if (lanes.empty()) {
    return "0";  // `{}` is not legal SV; keep the old empty-concat guard
  }
  return builder_.create_concat_stmts(lanes);
}

// Shared base+offset math for packed element/range selects and member access.
// Returns the lowered value with the selected field shifted down to bit 0.
std::string Slang_context::lower_select(const slang::ast::Expression& expr) {
  auto ti = tinfo(*expr.type);
  const auto* aggregate = lhs_base_symbol(expr);
  if (aggregate != nullptr && held_as_bits(*aggregate)) {
    Packed_lv lv;
    if (resolve_packed_lvalue(expr, lv) && !lv.window) {
      if (lv.in_range == "false") {
        return "0";  // a constant element past an unpacked array reads the default
      }
      auto value = to_int_value(read_symbol(*lv.base, expr.sourceRange));
      auto offset = lv.dyn_off.empty()  ? std::to_string(lv.const_off)
                    : lv.const_off == 0 ? lv.dyn_off
                                        : builder_.create_plus_stmts(lv.dyn_off, std::to_string(lv.const_off));
      auto result = trunc_to(builder_.create_sra_stmts(value, offset), ti.bits);
      if (!lv.in_range.empty()) {
        auto guarded = fresh_local("aggregate_read");
        builder_.create_declare_stmts(guarded, "mut", mask_text(ti.bits), "0");
        builder_.create_assign_stmts(guarded, "0");
        auto branch = builder_.create_if_stmt(false);
        builder_.add_if_cond(branch, lv.in_range);
        builder_.push_stmts(builder_.add_if_stmts(branch));
        builder_.create_assign_stmts(guarded, result);
        builder_.pop_stmts();
        result = guarded;
      }
      return ti.is_signed ? builder_.create_sext_stmts(result, std::to_string(ti.bits - 1)) : result;
    }
  }

  if (expr.kind == ExpressionKind::MemberAccess) {
    const auto& ma = expr.as<slang::ast::MemberAccessExpression>();
    if (ma.member.kind != slang::ast::SymbolKind::Field || !bit_layout_type(*ma.value().type)) {
      emit_unsupported(expr.sourceRange, "unsupported-member-access", "only packed-struct field access is supported");
      return "0";
    }
    // Field read of a struct-element (tuple) memory: `mem[idx].field` lowers to
    // a fused per-field tuple_get (detuple -> tuple_get(d, mem.field, idx)),
    // avoiding a whole-element reconstruct + re-extract.
    if (ma.value().kind == ExpressionKind::ElementSelect) {
      std::vector<const slang::ast::Expression*> sels;
      const auto& mbase = *peel_unpacked_chain(ma.value(), sels);
      const auto* base_sym = resolve_base_symbol(mbase);
      if (base_sym != nullptr && !flat_port_syms_.contains(base_sym)) {
        auto mit = mem_info_.find(base_sym);
        if (mit != mem_info_.end() && mit->second.is_tuple && sels.size() == mit->second.rank()) {
          const auto mi = mit->second;  // a COPY: lowering a selector can rehash mem_info_
          const auto& field = ma.member.as<slang::ast::FieldSymbol>();
          if (const auto* f = find_tuple_field(mi, field.name)) {
            const auto addr = build_unpacked_address(mi, sels);
            auto d = emit_guarded_read(addr, f->bits, f->is_signed,
                                       [&](const std::string& idx) { return emit_field_read_chain(lname_of(*base_sym), idx, f->name); });
            return f->is_signed ? builder_.create_sext_stmts(d, std::to_string(f->bits - 1)) : d;
          }
        }
      }
    }
    // A NESTED field read (`a.b.c`): walk the MemberAccess chain down to its
    // base NamedValue and join the field path, so it resolves to exactly the
    // SAME dotted leaf a one-level access resolves to. Every fast path below is
    // guarded on the base being a NamedValue, so before this a nested chain fell
    // through to the generic select at the end of this branch — extract the
    // whole enclosing sub-struct, then shift the field out. That read is
    // OVER-WIDE: it covers sibling lanes it never uses, so writing field X while
    // reading disjoint field Y looked like a self-reference on one word and
    // produced a FALSE combinational cycle. See struct_port_fields' recursive
    // flatten and lhd/tests/struct_nested_field_leaf_test.sh.
    {
      std::vector<std::string_view> path;
      const slang::ast::Expression* cur = &expr;
      while (cur->kind == ExpressionKind::MemberAccess) {
        const auto& m = cur->as<slang::ast::MemberAccessExpression>();
        if (m.member.kind != slang::ast::SymbolKind::Field) {
          break;
        }
        path.push_back(m.member.name);
        cur = &m.value();
      }
      if (!path.empty() && cur->kind == ExpressionKind::NamedValue) {
        std::string dotted;
        for (auto it = path.rbegin(); it != path.rend(); ++it) {
          if (!dotted.empty()) {
            dotted += '.';
          }
          dotted += std::string(*it);
        }
        const auto& bsym = cur->as<slang::ast::NamedValueExpression>().symbol;
        if (const auto* bsi = bundle_port_of(bsym)) {
          // M7: field read of a BUNDLE port at any depth — a plain read of the
          // dotted io leaf (`req.cmd`), the hand-flattened-twin form the SSA
          // port flatten produces. A part-select WITHIN a field (`req.f[3:0]`)
          // recurses here through the generic select path below, so its offset
          // math is already field-relative.
          if (const auto* f = find_struct_field(*bsi, dotted)) {
            return read_leaf(absl::StrCat(bundle_port_read_base(bsym), ".", f->name));
          }
          // A WHOLE SUB-STRUCT read (`ctrl.req`) is deliberately NOT special-cased.
          // An interior level is a name PREFIX, never a leaf entry, so it falls
          // through to the generic tail below, which reconstructs from all the
          // port's leaves and slices. That read is over-wide — and a narrower
          // subtree-only reconstruct WAS written here and then REMOVED, because
          // no fixture could tell the two apart. Once the leaves are separate
          // NETS the over-wide read is harmless: the slice provably drops the
          // sibling lanes and constprop folds the dependency away. The
          // word-level cycle needed a `set_mask` CHAIN ON ONE NET, which a
          // per-leaf port can no longer form. (A struct VARIABLE still can —
          // that is vpu_ctrl; see lhdsuite fixme.md issue 1b.) Do not re-add it
          // without a fixture that fails first.
        }
      }
    }
    // Field read of a scalar packed-struct VARIABLE lowered as a bundle:
    // `io.operation` is just the leaf net (an independent wire), not a bit-slice
    // of a flat `io` bus. (`io.operation[4]` then bit-selects this leaf.)
    if (ma.value().kind == ExpressionKind::NamedValue) {
      const auto& bsym = ma.value().as<slang::ast::NamedValueExpression>().symbol;
      if (is_scalar_struct_var(bsym)) {
        if (!declared_.contains(&bsym)) {
          declare_value_symbol(bsym, /*force_reg=*/false);
        }
        const auto& field = ma.member.as<slang::ast::FieldSymbol>();
        if (auto it = struct_var_info_.find(&bsym); it != struct_var_info_.end()) {
          if (const auto* f = find_struct_field(it->second, field.name)) {
            // A real-tuple struct reads the field via tuple_get; a flat-leaf struct
            // (mut, or a wire with nested fields) uses its leaf net directly.
            return it->second.is_tuple ? read_struct_field_get(lname_of(bsym), f->name) : read_leaf(absl::StrCat(lname_of(bsym), ".", f->name));
          }
        }
      }
    }
    const auto& field = ma.member.as<slang::ast::FieldSymbol>();
    auto bi = tinfo(*ma.value().type);
    auto p = to_pattern(to_int_value(lower_rvalue(ma.value())), bi.bits, bi.is_signed);
    auto lo = field_bit_offset(*ma.value().type, field);
    auto r = extract_field(p, lo, ti.bits);
    return ti.is_signed ? builder_.create_sext_stmts(r, std::to_string(ti.bits - 1)) : r;
  }

  const auto& base = expr.kind == ExpressionKind::ElementSelect ? expr.as<slang::ast::ElementSelectExpression>().value()
                                                                : expr.as<slang::ast::RangeSelectExpression>().value();
  const auto& base_ty = base.type->getCanonicalType();

  if (base_ty.isUnpackedArray()) {
    return lower_unpacked_read(expr);
  }

  // An ELEMENT-select of a packed 2-D reg that was memory-ized (register file):
  // route to the memory read path even though the base is a packed array. Only
  // a single-element select of the memory-ized base — a sub-bit/range select of
  // an element keeps the bit-slice path (it would resolve a deeper base).
  if (expr.kind == ExpressionKind::ElementSelect && base.kind != ExpressionKind::ElementSelect && base.kind != ExpressionKind::RangeSelect) {
    const auto* base_sym = resolve_base_symbol(base);
    if (base_sym != nullptr && !flat_port_syms_.contains(base_sym) && mem_info_.contains(base_sym) && packed_by_entry(*base_sym)) {
      return lower_unpacked_read(expr);
    }
  }

  if (!base_ty.isIntegral() || !base_ty.hasFixedRange()) {
    emit_unsupported(expr.sourceRange, "unsupported-select-base", "selects are only supported on packed integral values");
    return "0";
  }

  auto range = base_ty.getFixedRange();
  auto bi = tinfo(base_ty);
  int stride = 1;
  if (base_ty.isPackedArray()) {
    stride = static_cast<int>(base_ty.getArrayElementType()->getBitWidth());
  }

  // A whole-element select `vec[const]` of a BUNDLE PORT array routes to the
  // element's independent leaf net. A sub-element / dynamic / range select falls
  // through to the generic path, which reconstructs the whole value from the
  // leaves via lower_rvalue(base) below.
  if (expr.kind == ExpressionKind::ElementSelect && base.kind == ExpressionKind::NamedValue) {
    const auto& bsym = base.as<slang::ast::NamedValueExpression>().symbol;
    if (const Struct_info* array_info = bundle_port_of(bsym); array_info != nullptr && base_ty.isPackedArray() && ti.bits == stride) {
      const auto& es = expr.as<slang::ast::ElementSelectExpression>();
      const auto leaf_base = bundle_port_read_base(bsym);
      // A reference, not a copy: a dynamic select below asks for every lane, so
      // copying the field table per access is O(lanes * fields) of churn on the
      // arrays this path exists for.
      const auto& fields = array_info->fields;
      auto read_lane = [&](int64_t idx) {
        const auto prefix = absl::StrCat("e", idx);
        const auto dot_prefix = absl::StrCat(prefix, ".");  // hoisted: the loop below asks per field
        std::string value;
        for (const auto& f : fields) {
          if (f.name != prefix && !std::string_view(f.name).starts_with(dot_prefix)) {
            continue;
          }
          auto part = to_pattern(read_leaf(absl::StrCat(leaf_base, ".", f.name)), f.bits, f.is_signed);
          const auto rel = f.off - idx * stride;
          if (rel != 0) {
            part = builder_.create_shl_stmts(part, std::to_string(rel));
          }
          value = value.empty() ? part : builder_.create_bit_or_stmts({value, part});
        }
        return value;
      };
      if (auto ci = try_eval_int(es.selector())) {
        int64_t idx = range.isDescending() ? (*ci - range.lower()) : (range.upper() - *ci);
        if (auto value = read_lane(idx); !value.empty()) {
          return ti.is_signed ? builder_.create_sext_stmts(value, std::to_string(stride - 1)) : value;
        }
      } else {
        // Preserve the aggregate as positional element refs at this access
        // boundary. uPass recognizes a runtime tuple_get over those refs and
        // lowers it to Hotmux, avoiding a permanent concat+shift cone. Append
        // an explicit unknown lane so the Hotmux's mandatory else arm matches
        // SystemVerilog out-of-range selection instead of aliasing the final
        // valid element.
        {
          // Build every lane value before the tuple node. read_lane can emit
          // masks/shifts/ors (and constant-folded temporaries); creating the
          // tuple first would make its children forward-reference those
          // producers, so uPass sees unresolved slots while lowering the
          // runtime tuple_get.
          // A lane with no matching leaf yields "" — an empty ref child would
          // be a malformed tuple, so fall through to the generic flat-value
          // path instead (same guard the constant-index branch above has).
          std::vector<std::string> lanes;
          lanes.reserve(range.width());
          bool every_lane_read = true;
          for (int64_t lane_idx = 0; lane_idx < static_cast<int64_t>(range.width()); ++lane_idx) {
            lanes.push_back(read_lane(lane_idx));
            every_lane_read = every_lane_read && !lanes.back().empty();
          }
          if (every_lane_read && !lanes.empty()) {
            auto index = to_int_value(lower_rvalue(es.selector()));
            if (range.isDescending()) {
              if (range.lower() != 0) {
                index = builder_.create_minus_stmts(index, std::to_string(range.lower()));
              }
            } else {
              index = builder_.create_minus_stmts(std::to_string(range.upper()), index);
            }

            auto& ln = *builder_.lnast;
            auto tuple = builder_.create_lnast_tmp();
            auto tuple_op = builder_.add_child(Lnast_ntype::create_tuple_add());
            ln.add_child(tuple_op, Lnast_node::create_ref(tuple));
            for (const auto& lane : lanes) {
              ln.add_child(tuple_op, Lnast_node::create_ref(lane));
            }
            std::string xbits(static_cast<size_t>(stride), '?');
            ln.add_child(tuple_op, Lnast_node::create_const(absl::StrCat("0ub", xbits)));

            auto result = builder_.create_lnast_tmp();
            auto get = builder_.add_child(Lnast_ntype::create_tuple_get());
            ln.add_child(get, Lnast_node::create_ref(result));
            ln.add_child(get, Lnast_node::create_ref(tuple));
            builder_.add_value_child_pub(get, index);
            return ti.is_signed ? builder_.create_sext_stmts(result, std::to_string(stride - 1)) : result;
          }
        }
      }
    }
  }

  auto p = to_pattern(to_int_value(lower_rvalue(base)), bi.bits, bi.is_signed);

  // (selected width in bits, low element index normalized to 0-based)
  int sel_bits = ti.bits;
  std::optional<int64_t> const_low;
  std::string dyn_low;        // 0-based element index expression
  bool comptime_dyn = false;  // dyn_low is a COMPTIME pkg-param expression
  bool provably_oob = false;  // a dynamic select that can never land inside the vector

  // Closed interval of an integral expression, for the one question the dynamic
  // select asks: can the selected elements ever overlap the declared range?
  // Constants, +/- and value-preserving conversions are tracked; anything else
  // is bounded by its type. nullopt = unknown (never claims out-of-range).
  using Ival = std::optional<std::pair<int64_t, int64_t>>;
  std::function<Ival(const slang::ast::Expression&)> interval = [&](const slang::ast::Expression& e) -> Ival {
    if (auto c = try_eval_int(e)) {
      return std::make_pair(*c, *c);
    }
    if (!e.type->isIntegral() || e.type->getBitWidth() > 62) {
      return std::nullopt;
    }
    const int64_t w = e.type->getBitWidth();
    const Ival by_typ = e.type->isSigned() ? Ival(std::make_pair(-(int64_t{1} << (w - 1)), (int64_t{1} << (w - 1)) - 1))
                                           : Ival(std::make_pair(int64_t{0}, (int64_t{1} << w) - 1));
    auto fits = [&](const Ival& v) { return v && v->first >= by_typ->first && v->second <= by_typ->second; };
    if (e.kind == ExpressionKind::Conversion) {
      const auto& op = e.as<slang::ast::ConversionExpression>().operand();
      if (op.type->isIntegral() && (op.type->isSigned() == e.type->isSigned() || !op.type->isSigned())) {
        if (auto v = interval(op); fits(v)) {
          return v;
        }
      }
      return by_typ;
    }
    if (e.kind == ExpressionKind::BinaryOp) {
      const auto& b = e.as<slang::ast::BinaryExpression>();
      if (b.op == slang::ast::BinaryOperator::Add || b.op == slang::ast::BinaryOperator::Subtract) {
        auto l = interval(b.left());
        auto r = interval(b.right());
        if (l && r) {
          Ival v = b.op == slang::ast::BinaryOperator::Add ? Ival(std::make_pair(l->first + r->first, l->second + r->second))
                                                           : Ival(std::make_pair(l->first - r->second, l->second - r->first));
          if (fits(v)) {
            return v;
          }
        }
      }
    }
    return by_typ;
  };

  auto normalize = [&](const slang::ast::Expression& idx, int64_t width_down, int64_t width_up) -> std::pair<std::optional<int64_t>, std::string> {
    // bottom element of the selection, 0-based from the LSB end
    if (auto ci = try_eval_int(idx)) {
      // Provenance: a comptime index NAMING a package param (`sigs[PKG_BIT]`,
      // `x[PKG_SZ-1]`) keeps the name — emit the bias arithmetic symbolically
      // via the dynamic route; comptime_dyn skips its runtime wrap-guards (the
      // amount folds back to this very constant on recompile).
      if (!(options_.preserve_param_provenance && contains_package_param(idx))) {
        int64_t bottom = range.isDescending() ? (*ci - range.lower() - (width_down - 1)) : (range.upper() - *ci - (width_up - 1));
        return {bottom, {}};
      }
      comptime_dyn = true;
    }
    if (auto iv = interval(idx)) {
      // Elements [bottom, bottom + span - 1], 0-based from the LSB end, for every
      // selector value in the interval. Entirely outside the vector is X
      // (IEEE 1800 11.5.1), never a negative shift amount.
      const int64_t span = std::max(width_down, width_up);
      const int64_t b_a = range.isDescending() ? iv->first - range.lower() - (width_down - 1) : range.upper() - (width_up - 1) - iv->first;
      const int64_t b_b = range.isDescending() ? iv->second - range.lower() - (width_down - 1) : range.upper() - (width_up - 1) - iv->second;
      const int64_t b_low = std::min(b_a, b_b);
      const int64_t b_high = std::max(b_a, b_b);
      if (b_high + span - 1 < 0 || b_low >= static_cast<int64_t>(range.width())) {
        provably_oob = true;
      }
    }
    auto v = to_int_value(lower_rvalue(idx));  // selector value (settled rules apply)
    if (range.isDescending()) {
      int64_t bias = range.lower() + (width_down - 1);
      return {std::nullopt, bias == 0 ? v : builder_.create_minus_stmts(v, std::to_string(bias))};
    }
    int64_t bias = range.upper() - (width_up - 1);
    return {std::nullopt, builder_.create_minus_stmts(std::to_string(bias), v)};
  };

  if (expr.kind == ExpressionKind::ElementSelect) {
    const auto& es = expr.as<slang::ast::ElementSelectExpression>();
    std::tie(const_low, dyn_low) = normalize(es.selector(), 1, 1);
  } else {
    const auto& rs = expr.as<slang::ast::RangeSelectExpression>();
    using slang::ast::RangeSelectionKind;
    auto kind = rs.getSelectionKind();
    if (kind == RangeSelectionKind::Simple) {
      auto l = try_eval_int(rs.left());
      auto r = try_eval_int(rs.right());
      if (!l || !r) {
        emit_error(expr.sourceRange, "non-const-range", "syntax", "simple range bounds must be compile-time constants");
        return "0";
      }
      int64_t lo_idx = range.isDescending() ? std::min(*l, *r) - range.lower() : range.upper() - std::max(*l, *r);
      const_low = lo_idx;
    } else {
      int64_t w = sel_bits / stride;  // element count of the slice
      if (kind == RangeSelectionKind::IndexedUp) {
        // [e +: W]: e is the low (little-endian) / first-declared (big) element
        std::tie(const_low, dyn_low) = normalize(rs.left(), 1, w);
      } else {  // IndexedDown [e -: W]: e is the high element
        std::tie(const_low, dyn_low) = normalize(rs.left(), w, 1);
      }
    }
  }

  if (provably_oob) {
    emit_warning(expr.sourceRange, "select-out-of-range", "bitwidth", "select is entirely outside the declared range: reads X");
    return absl::StrCat("0ub", std::string(static_cast<size_t>(sel_bits), '?'));
  }

  if (const_low) {
    int64_t lo_bit = *const_low * stride;
    if (lo_bit < 0 || lo_bit + sel_bits > bi.bits) {
      // The bits outside the vector read X (0 here, a refinement); the bits
      // inside keep their positions in the result -- clamping lo to 0 used to
      // shift them.
      emit_warning(expr.sourceRange, "select-out-of-range", "bitwidth", "constant select is out of the declared range: those bits read X");
      const int64_t in_lo = std::max<int64_t>(lo_bit, 0);
      const int64_t in_hi = std::min<int64_t>(lo_bit + sel_bits, bi.bits);
      if (in_lo >= in_hi) {
        return absl::StrCat("0ub", std::string(static_cast<size_t>(sel_bits), '?'));
      }
      auto r = extract_field(p, in_lo, static_cast<int>(in_hi - in_lo));
      if (in_lo > lo_bit) {
        r = builder_.create_shl_stmts(r, std::to_string(in_lo - lo_bit));
      }
      return ti.is_signed ? builder_.create_sext_stmts(r, std::to_string(ti.bits - 1)) : r;
    }
    auto r = extract_field(p, lo_bit, sel_bits);
    return ti.is_signed ? builder_.create_sext_stmts(r, std::to_string(ti.bits - 1)) : r;
  }

  // The settled net of a variable that this driver also writes, or feeds: only
  // the bits that the position can reach, or the read looks like a loop.
  if (base.kind == ExpressionKind::NamedValue || base.kind == ExpressionKind::HierarchicalValue) {
    const auto& sym = interface_signal(base.as<slang::ast::ValueExpressionBase>().symbol);
    if (const auto split = wire_split_tmp_.find(&sym); split != wire_split_tmp_.end() && lname_of(sym) != split->second) {
      if (const auto reach = reach_of(expr); reach && reach->placed && reach->lo < reach->hi && (reach->lo > 0 || reach->hi < bi.bits)) {
        p = extract_field(p, reach->lo, static_cast<int>(reach->hi - reach->lo));
        if (reach->lo > 0) {
          p = builder_.create_shl_stmts(p, std::to_string(reach->lo));
        }
      }
    }
  }

  // dynamic: shift the value down, then constant-mask. An indexed select can
  // reach below the declared range (x territory); bias both sides so the
  // shift amount stays non-negative for any in-or-near-range index.
  std::string shamt = dyn_low;
  if (stride != 1) {
    shamt = builder_.create_mult_stmts(shamt, std::to_string(stride));
  }
  if (comptime_dyn) {
    // COMPTIME symbolic amount (provenance): the value is a known in-range
    // constant on recompile, so the runtime wrap-guard widening below is
    // unnecessary — a plain shift+mask keeps the emitted text readable.
    auto r = trunc_to(builder_.create_sra_stmts(p, shamt), sel_bits);
    return ti.is_signed ? builder_.create_sext_stmts(r, std::to_string(ti.bits - 1)) : r;
  }
  const int bias = sel_bits;
  // `+ bias` is plain IR arithmetic: bitwidth infers the Sum wide enough for the
  // carry, and cgen honours that width (Verilog SELF-determines a shift's amount
  // operand, so cgen's create_locals lands it in a declared variable instead of
  // folding it into the shift text — see the shift-amount pass there).
  //
  // Do NOT pre-widen `shamt` with a zero-extending get_mask here. That used to
  // guard the same carry -- "a 4-bit idx makes `idx + 1 == 0` at idx==15" -- back
  // when cgen dropped it, but it works by REINTERPRETING the index as unsigned,
  // which silently discards the sign of a SIGNED index: `a[$signed(b) +: 4]` with
  // b = 3'b111 became `31 + 4 = 35` instead of `-1 + 4 = 3`, so the select read 0
  // where the source keeps a[2:0]. cvc5 refuted that graph against the intended
  // lowering (witness a=1 b=5: 8 vs 0) -- the emitted Verilog only looked right
  // because cgen's truncation cancelled it. Keeping `shamt` at its own
  // signedness lets `sext(b) + bias` stay signed and land in 0..bi.bits.
  auto shifted = builder_.create_sra_stmts(builder_.create_shl_stmts(p, std::to_string(bias)), builder_.create_plus_stmts(shamt, std::to_string(bias)));
  auto r = trunc_to(shifted, sel_bits);
  return ti.is_signed ? builder_.create_sext_stmts(r, std::to_string(ti.bits - 1)) : r;
}

std::string Slang_context::lower_call(const slang::ast::CallExpression& expr) {
  if (expr.isSystemCall()) {
    auto name = expr.getSubroutineName();
    auto args = expr.arguments();
    if (name == "$test$plusargs" || name == "$value$plusargs") {
      emit_unsupported(expr.sourceRange, "plusarg-placement", "plusarg reads require a simulation-only initial block and cannot affect hardware");
      return "0";
    }
    if ((name == "$signed" || name == "$unsigned") && args.size() == 1) {
      const auto& a = *args[0];
      auto ai = tinfo(*a.type);
      auto v = to_int_value(lower_rvalue(a));
      if (name == "$signed") {
        auto p = to_pattern(v, ai.bits, ai.is_signed);
        return builder_.create_sext_stmts(p, std::to_string(ai.bits - 1));
      }
      return to_pattern(v, ai.bits, ai.is_signed);
    }
    // `$past(x, n)` and the edge functions built on it. The history comes from
    // a REAL flop chain in the design (declare_past_chains / the epilogue
    // update), not from a monitor-side trick: a flop inside a combinational
    // monitor would be a fresh free symbol every step and would silently refute
    // tautologies, which is why the Pyrope formal-block path resolves history by
    // indexing the unroll instead. Here the state belongs to the design, so the
    // BMC/induction engine models it correctly.
    if ((name == "$past" || name == "$rose" || name == "$fell" || name == "$stable" || name == "$changed") && !args.empty()) {
      if (args[0]->kind != slang::ast::ExpressionKind::NamedValue) {
        emit_unsupported(expr.sourceRange, "unsupported-past", std::string(name) + " takes one signal; an expression argument is not supported");
        return "0";
      }
      const auto& sym = args[0]->as<slang::ast::NamedValueExpression>().symbol;
      int n = 1;
      if (name == "$past" && args.size() >= 2) {
        auto d = try_eval_int(*args[1]);
        if (!d || *d < 0) {
          emit_unsupported(expr.sourceRange, "unsupported-past", "$past() depth must be a literal cycle count");
          return "0";
        }
        n = static_cast<int>(*d);
      }
      const auto cur = to_int_value(lower_rvalue(*args[0]));
      const auto prev = to_int_value(past_ref(sym, name == "$past" ? n : 1, expr.sourceRange));
      if (name == "$past") {
        return prev;
      }
      // rose/fell/stable/changed are sugar over one cycle of history, and the
      // four do NOT read the operand the same way.
      //
      // $rose/$fell are defined on the LEAST SIGNIFICANT BIT alone (IEEE
      // 1800-2017 16.9.3), so a wider operand must be masked to bit 0 — not
      // compared against zero. This used to be `!= 0`, i.e. "any bit set",
      // which agrees only for a 1-bit operand: on a 2-bit `x` stepping
      // 2'b10 -> 2'b01 the LSB rises, so `$rose(x)` is TRUE, while nonzero ->
      // nonzero made it false. yosys masks with `& 1` in the same place
      // (frontends/ast/simplify.cc, the $rose/$fell rewrite).
      //
      // $stable/$changed ARE whole-expression comparisons, so they keep the
      // unmasked values below.
      //
      // The comparisons yield pyrope BOOLs, but a SystemVerilog expression is
      // integer-valued (SV has no bool type), so each is converted back on the
      // way out -- otherwise `$rose(a) == (a && !$past(a))` fails typecheck
      // with "`==` requires both operands to be the same type".
      const auto cur_nz = mark_bool(builder_.create_ne_stmts(builder_.create_bit_and_stmts(cur, "1"), "0"));
      const auto prev_nz = mark_bool(builder_.create_ne_stmts(builder_.create_bit_and_stmts(prev, "1"), "0"));
      if (name == "$rose") {
        return to_int_value(mark_bool(builder_.create_log_and_stmts(cur_nz, mark_bool(builder_.create_log_not_stmts(prev_nz)))));
      }
      if (name == "$fell") {
        return to_int_value(mark_bool(builder_.create_log_and_stmts(prev_nz, mark_bool(builder_.create_log_not_stmts(cur_nz)))));
      }
      if (name == "$stable") {
        return to_int_value(mark_bool(builder_.create_eq_stmts(cur, prev)));
      }
      return to_int_value(mark_bool(builder_.create_ne_stmts(cur, prev)));  // $changed
    }
    if (name == "$countones" && args.size() == 1) {
      const auto& a = *args[0];
      auto ai = tinfo(*a.type);
      auto v = to_pattern(to_int_value(lower_rvalue(a)), ai.bits, ai.is_signed);
      // popcount via per-bit sum is wasteful for wide values; cap it.
      if (ai.bits > 64) {
        emit_unsupported(expr.sourceRange, "wide-countones", "$countones on values wider than 64 bits");
        return "0";
      }
      std::string acc = builder_.create_bit_and_stmts(v, "1");
      for (int i = 1; i < ai.bits; ++i) {
        auto bit = builder_.create_bit_and_stmts(builder_.create_sra_stmts(v, std::to_string(i)), "1");
        acc = builder_.create_plus_stmts(acc, bit);
      }
      return acc;
    }
    // $onehot0(x): at most one bit set, i.e. (x & (x - 1)) == 0.
    // $onehot(x): exactly one bit set, i.e. that and x != 0.
    if ((name == "$onehot" || name == "$onehot0") && args.size() == 1) {
      const auto& a = *args[0];
      auto ai = tinfo(*a.type);
      auto v = trunc_to(to_int_value(lower_rvalue(a)), ai.bits);
      auto dec = trunc_to(builder_.create_minus_stmts(v, "1"), ai.bits);
      auto ok = mark_bool(builder_.create_eq_stmts(builder_.create_bit_and_stmts(v, dec), "0"));
      if (name == "$onehot") {
        ok = mark_bool(builder_.create_log_and_stmts(ok, mark_bool(builder_.create_ne_stmts(v, "0"))));
      }
      return to_int_value(ok);
    }
    // constant system calls ($clog2, $bits, ...) fold in tier 1
    emit_unsupported(expr.sourceRange, "unsupported-system-call", std::string("system call '") + std::string(name) + "' is not supported by --reader slang");
    return "0";
  }

  // User function: inline the body for synthesizable, input-only functions.
  const auto* sub = std::get<const slang::ast::SubroutineSymbol*>(expr.subroutine);
  if (sub != nullptr && sub->subroutineKind == slang::ast::SubroutineKind::Function && sub->returnValVar != nullptr && !expr.hasOutputArgs()
      && !sub->flags.has(slang::ast::MethodFlags::DPIImport)) {
    return inline_call(expr, *sub);
  }

  // A DPI-C import has no hardware body: like yosys-slang, which executes its empty
  // body, every output/inout argument and the return value read X (the unknown
  // policy then decides, e.g. compile.unknown_zero / synth's setundef-zero). Vortex's
  // FPU_DSP branch calls dpi_fsqrt/dpi_fdiv/dpi_fmadd from always_comb this way.
  if (sub != nullptr && sub->flags.has(slang::ast::MethodFlags::DPIImport)) {
    emit_warning(expr.sourceRange, "dpi-call-x", "unsupported",
                 std::string("DPI import '") + std::string(expr.getSubroutineName())
                     + "' has no hardware body: its outputs and return value read X (synthesis semantics)");
    const auto formals = sub->getArguments();
    const auto actuals = expr.arguments();
    for (size_t i = 0; i < formals.size() && i < actuals.size(); ++i) {
      if (formals[i]->direction == slang::ast::ArgumentDirection::In || actuals[i] == nullptr) {
        continue;
      }
      const slang::ast::Expression* lhs = actuals[i];
      if (lhs->kind == ExpressionKind::Assignment) {
        lhs = &lhs->as<slang::ast::AssignmentExpression>().left();
      }
      if (lhs->type == nullptr) {
        continue;
      }
      const int bits = tinfo(*lhs->type).bits;
      if (bits <= 0) {
        continue;
      }
      const bool saved = current_assign_nonblocking_;
      current_assign_nonblocking_ = false;
      assign_to(*lhs, absl::StrCat("0ub", std::string(static_cast<size_t>(bits), '?')));
      current_assign_nonblocking_ = saved;
    }
    if (sub->returnValVar != nullptr && expr.type != nullptr) {
      const int bits = tinfo(*expr.type).bits;
      if (bits > 0) {
        return absl::StrCat("0ub", std::string(static_cast<size_t>(bits), '?'));
      }
    }
    return "0";
  }

  emit_unsupported(expr.sourceRange, "unsupported-function-call",
                   std::string("call to '") + std::string(expr.getSubroutineName())
                       + "' is not supported by --reader slang yet (only compile-time evaluable functions fold)");
  return "0";
}

std::string Slang_context::inline_call(const slang::ast::CallExpression& expr, const slang::ast::SubroutineSymbol& sub) {
  if (memo_ != nullptr) {
    if (const auto it = memo_->calls.find(&expr); it != memo_->calls.end()) {
      return it->second;
    }
  }
  const Eval_once once(*this);
  if (inline_depth_ > 32) {
    emit_unsupported(expr.sourceRange, "unsupported-function-call", std::string("call to '") + std::string(sub.name) + "' exceeds the inline-recursion limit");
    return "0";
  }
  auto formals = sub.getArguments();
  auto actuals = expr.arguments();
  if (formals.size() != actuals.size()) {
    emit_unsupported(expr.sourceRange, "unsupported-function-call", "function argument count mismatch");
    return "0";
  }

  // Snapshot all actual-argument values BEFORE binding the formals (the formals
  // are shared symbols across call sites, so binding first could alias).
  std::vector<std::string> argv;
  std::vector<slang_release::Drive> drives;
  argv.reserve(actuals.size());
  drives.reserve(actuals.size());
  // A formal is an integer variable: a comparison actual (`f(a < b)`) is a
  // boolean and must land as 0/1, as any other variable write does.
  for (size_t i = 0; i < actuals.size(); ++i) {
    argv.push_back(to_int_value(lower_rvalue(*actuals[i])));
    drives.push_back(is_tracked(*formals[i]) ? lower_drive(*actuals[i]) : slang_release::Drive{});
  }
  // Each call binds its OWN copy of the subroutine's variables (formals, the
  // return slot, body locals): the symbols are shared by every call site, and
  // a declaration emitted once -- inside the FIRST call's branch scope -- left
  // the later calls writing a name with no declared type in their scope, whose
  // range was then inferred from one call's actual (`f0(fb[4])` pinned `a0` to
  // [0, 1] and `f0(w)` no longer fit; random Verilog fuzz). Restored below.
  struct Saved_binding {
    const slang::ast::Symbol* sym;
    std::optional<std::string> name;
    bool declared;
  };
  std::vector<Saved_binding> saved_bindings;
  absl::flat_hash_set<const slang::ast::Symbol*> rebound;
  struct Restore_bindings {
    Slang_context& ctx;
    std::vector<Saved_binding>& saved;
    ~Restore_bindings() {
      for (auto it = saved.rbegin(); it != saved.rend(); ++it) {
        if (it->name) {
          ctx.sym_lname_[it->sym] = *it->name;
        } else {
          ctx.sym_lname_.erase(it->sym);
        }
        if (it->declared) {
          ctx.declared_.insert(it->sym);
        } else {
          ctx.declared_.erase(it->sym);
        }
      }
    }
  } restore_bindings{*this, saved_bindings};
  const std::function<void(const slang::ast::Symbol&)> rebind = [&](const slang::ast::Symbol& sym) {
    if (!rebound.insert(&sym).second) {
      return;
    }
    if (const auto* value = sym.as_if<slang::ast::ValueSymbol>(); value != nullptr && is_tracked(*value)) {
      rebind(drive_symbol(*value));
    }
    const auto it = sym_lname_.find(&sym);
    saved_bindings.push_back({&sym, it == sym_lname_.end() ? std::nullopt : std::optional<std::string>(it->second), declared_.contains(&sym)});
    std::string stem;
    for (const char c : sym.name) {
      stem.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
    }
    sym_lname_[&sym] = fresh_local(stem.empty() ? std::string("fn_var") : stem);
    declared_.erase(&sym);
  };
  for (const auto* fa : formals) {
    rebind(*fa);
  }
  if (sub.returnValVar != nullptr) {
    rebind(*sub.returnValVar);
  }
  // Locals of nested `begin ... end` blocks are members of StatementBlock
  // scopes, not of the subroutine itself: walk them too (never into a nested
  // subroutine, whose own calls rebind their own variables).
  std::function<void(const slang::ast::Scope&)> rebind_scope = [&](const slang::ast::Scope& scope) {
    for (const auto& member : scope.members()) {
      if (member.kind == slang::ast::SymbolKind::Variable) {
        rebind(member);
      } else if (member.kind == slang::ast::SymbolKind::StatementBlock) {
        rebind_scope(member.as<slang::ast::StatementBlockSymbol>());
      }
    }
  };
  rebind_scope(sub);
  for (size_t i = 0; i < formals.size(); ++i) {
    const auto& fa = *formals[i];
    if (fa.direction != slang::ast::ArgumentDirection::In) {
      emit_unsupported(expr.sourceRange, "unsupported-function-call", "only pure input-argument functions can be inlined by --reader slang");
      return "0";
    }
    declare_value_symbol(fa, /*force_reg=*/false);
    // A struct-typed formal is declared as a per-field bundle (its reads route
    // through the leaves), so a flat whole store would be dead — split the
    // actual's value onto the leaves (same as assign_to's NamedValue path).
    const bool saved_nb = current_assign_nonblocking_;
    current_assign_nonblocking_ = false;  // formal binding is a blocking write
    if (!assign_struct_whole_value(fa, argv[i], expr.sourceRange.start())) {
      note_write(fa, /*nonblocking=*/false, expr.sourceRange.start());
      builder_.create_assign_stmts(lname_of(fa), argv[i]);
    }
    if (is_tracked(fa)) {
      builder_.create_assign_stmts(lname_of(drive_symbol(fa)), drive_bits(drives[i]));
    }
    current_assign_nonblocking_ = saved_nb;
  }

  const auto& rv = *sub.returnValVar;
  declare_value_symbol(rv, /*force_reg=*/false);

  // Lower the body with a function-return context active (Return assigns `rv`
  // and raises a per-call flag; statement lists guard everything after a
  // possible return). The flag is a normal mutable local so branch merging
  // preserves SystemVerilog early-return control flow.
  bool saved_in = in_function_call_;
  const auto* saved_ret = func_ret_sym_;
  auto saved_returned = std::move(func_returned_flag_);
  in_function_call_ = true;
  func_ret_sym_ = &rv;
  func_returned_flag_ = fresh_local("function_returned");
  // Declared: constant propagation drops the first write of an undeclared variable, and a path without a return then reads
  // an unknown flag.
  builder_.create_declare_stmts(func_returned_flag_, "mut", "1", "0");
  builder_.create_assign_stmts(func_returned_flag_, "0");
  // The body's own blocking writes set the assignment style; the caller may be in the middle of a
  // nonblocking write whose index or value holds this call (`d[f(i)] <= 1`).
  const bool saved_body_nb = current_assign_nonblocking_;
  ++inline_depth_;
  auto* const saved_memo = std::exchange(memo_, nullptr);  // the body can run several times in one expression
  lower_statement(sub.getBody());
  memo_ = saved_memo;
  --inline_depth_;
  current_assign_nonblocking_ = saved_body_nb;
  in_function_call_ = saved_in;
  func_ret_sym_ = saved_ret;
  func_returned_flag_ = std::move(saved_returned);

  // The SubroutineSymbol (including its formal and return symbols) is shared by
  // every call site.  Returning the mutable return variable by name aliases two
  // calls in one expression: `f(a) < f(b)` lowers both operands to the second
  // call's `f` variable and becomes `f < f`.  Snapshot the completed call into
  // a fresh SSA temp before another call can rebind the formals / overwrite the
  // return slot.
  auto result = builder_.create_lnast_tmp();
  builder_.create_assign_stmts(result, read_symbol(rv, expr.sourceRange));
  if (is_tracked(rv)) {
    auto drive = builder_.create_lnast_tmp();
    builder_.create_assign_stmts(drive, read_symbol(drive_symbol(rv), expr.sourceRange));
    call_drives_.insert_or_assign(&expr, mask_drive(tinfo(rv.getType()).bits, drive));
  }
  if (memo_ != nullptr) {
    memo_->calls.insert_or_assign(&expr, result);
  }
  return result;
}
