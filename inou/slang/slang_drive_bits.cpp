// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Which bits of each variable a driver writes and reads, found from the source
// before anything is lowered. The order of the drivers, the registers of a
// variable with several kinds of driver, and the difference between a latch and
// combinational logic depend on it.

#include <algorithm>
#include <numeric>
#include <utility>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Statement.h"
#include "slang/ast/expressions/AssertionExpr.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang_context.hpp"

using slang::ast::ExpressionKind;
using slang::ast::StatementKind;
using slang::ast::SymbolKind;

void Slang_module_state::Bit_ranges::add(int64_t lo, int64_t hi) {
  if (lo >= hi) {
    return;
  }
  auto it = at.upper_bound(lo);
  if (it != at.begin() && std::prev(it)->second >= lo) {
    --it;
    if (it->second >= hi) {
      return;
    }
    lo = it->first;
  }
  while (it != at.end() && it->first <= hi) {
    hi = std::max(hi, it->second);
    it = at.erase(it);
  }
  at.emplace_hint(it, lo, hi);
}

void Slang_module_state::Bit_ranges::add(const Bit_ranges& other) {
  for (const auto& [lo, hi] : other.at) {
    add(lo, hi);
  }
}

void Slang_module_state::Bit_ranges::remove(const Bit_ranges& other) {
  if (at.empty() || other.at.empty()) {
    return;
  }
  std::map<int64_t, int64_t> left;
  for (const auto& [first, hi] : at) {
    int64_t lo = first;
    auto it = other.at.upper_bound(lo);
    if (it != other.at.begin()) {
      lo = std::max(lo, std::prev(it)->second);
    }
    for (; it != other.at.end() && it->first < hi; ++it) {
      if (lo < it->first) {
        left.emplace_hint(left.end(), lo, it->first);
      }
      lo = std::max(lo, it->second);
    }
    if (lo < hi) {
      left.emplace_hint(left.end(), lo, hi);
    }
  }
  at = std::move(left);
}

void Slang_module_state::Bit_ranges::keep(const Bit_ranges& other) {
  auto outside = *this;
  outside.remove(other);
  remove(outside);
}

int64_t Slang_module_state::Bit_ranges::count() const {
  int64_t bits = 0;
  for (const auto& [lo, hi] : at) {
    bits += hi - lo;
  }
  return bits;
}

bool Slang_module_state::Bit_ranges::covers(int64_t lo, int64_t hi) const {
  const auto it = at.upper_bound(lo);
  return lo >= hi || (it != at.begin() && std::prev(it)->second >= hi);
}

bool Slang_module_state::Bit_ranges::covers(const Bit_ranges& other) const {
  return std::ranges::all_of(other.at, [this](const auto& r) { return covers(r.first, r.second); });
}

bool Slang_module_state::Bit_ranges::overlaps(int64_t lo, int64_t hi) const {
  const auto it = at.lower_bound(hi);
  return lo < hi && it != at.begin() && std::prev(it)->second > lo;
}

bool Slang_module_state::Bit_ranges::overlaps(const Bit_ranges& other) const {
  return std::ranges::any_of(other.at, [this](const auto& r) { return overlaps(r.first, r.second); });
}

Slang_module_state::Bit_ranges Slang_module_state::Drive_bits::written() const {
  auto all = fixed;
  all.add(moving);
  return all;
}

bool Slang_module_state::Drive_bits::placed() const { return !vague && !adrift && edges.size() < kMaxEdges && (least != 0 || !moving.empty()); }

bool Slang_module_state::Drive_bits::uneven() const { return !moving.empty() || least < fixed.count(); }

std::optional<Slang_context::Bit_reach> Slang_context::reach_of(const slang::ast::Expression& e) {
  // Elements lo..hi (counted from the low end) of what `r` selects.
  const auto narrow = [](Bit_reach r, int64_t lo, int64_t hi, int64_t stride, int64_t width) {
    r.first += lo * stride;
    r.last += hi * stride;
    r.width = width;
    r.step = lo == hi ? r.step : std::gcd(r.step, stride);
    r.lo = std::max(r.lo, r.first);
    r.hi = std::max(r.lo, std::min(r.hi, r.last + width));
    r.exact = r.exact && lo == hi;
    return r;
  };
  const auto adrift = [](Bit_reach r) {
    r.exact = false;
    r.placed = false;
    return r;
  };
  switch (e.kind) {
    case ExpressionKind::NamedValue:
    case ExpressionKind::HierarchicalValue: {
      const auto& sym = interface_signal(e.as<slang::ast::ValueExpressionBase>().symbol);
      const bool placed = bit_layout_type(sym.getType());
      const int64_t bits = placed ? tinfo(sym.getType()).bits : 1;
      return Bit_reach{.sym = &sym, .lo = 0, .hi = bits, .exact = true, .placed = placed, .first = 0, .last = 0, .width = bits};
    }
    case ExpressionKind::Conversion: {
      auto r = reach_of(e.as<slang::ast::ConversionExpression>().operand());
      return !r || !r->placed || (bit_layout_type(*e.type) && tinfo(*e.type).bits == r->width) ? r : adrift(*r);
    }
    case ExpressionKind::MemberAccess: {
      const auto& ma = e.as<slang::ast::MemberAccessExpression>();
      const auto r = reach_of(ma.value());
      if (!r || !r->placed) {
        return r ? std::optional(adrift(*r)) : r;
      }
      if (ma.member.kind != SymbolKind::Field || !bit_layout_type(*ma.value().type)) {
        return adrift(*r);
      }
      const auto offset = field_bit_offset(*ma.value().type, ma.member.as<slang::ast::FieldSymbol>());
      return narrow(*r, offset, offset, 1, tinfo(*e.type).bits);
    }
    case ExpressionKind::ElementSelect:
    case ExpressionKind::RangeSelect  : {
      const bool element = e.kind == ExpressionKind::ElementSelect;
      const auto& base = element ? e.as<slang::ast::ElementSelectExpression>().value() : e.as<slang::ast::RangeSelectExpression>().value();
      const auto r = reach_of(base);
      const auto& type = base.type->getCanonicalType();
      if (!r || !r->placed || !type.hasFixedRange() || !bit_layout_type(type)) {
        return r ? std::optional(adrift(*r)) : r;
      }
      const auto range = type.getFixedRange();
      const int64_t count = static_cast<int64_t>(range.width());
      const int64_t stride = type.isArray() ? tinfo(*type.getArrayElementType()).bits : 1;
      const int64_t width = tinfo(*e.type).bits;
      // The lowest element of a selection of `below` elements under and `above` over the index in Verilog's direction.
      const auto from = [&](const slang::ast::Expression& index, int64_t below, int64_t above) -> std::pair<int64_t, int64_t> {
        std::optional<std::pair<int64_t, int64_t>> at;
        if (const auto constant = try_eval_int(index)) {
          at = {*constant, *constant};
        } else {
          at = selector_bounds(index);
        }
        if (!at) {
          return {-below, count - 1};
        }
        const auto lo = range.isDescending() ? at->first - range.lower() - below : range.upper() - at->second - above;
        const auto hi = range.isDescending() ? at->second - range.lower() - below : range.upper() - at->first - above;
        if (lo == hi) {
          return {lo, hi};
        }
        return {std::max(lo, -width), std::min(hi, count)};  // nothing outside is touched
      };
      if (element) {
        const auto [lo, hi] = from(e.as<slang::ast::ElementSelectExpression>().selector(), 0, 0);
        return hi < lo ? narrow(*r, count, count, stride, 0) : narrow(*r, lo, hi, stride, width);
      }
      const auto& rs = e.as<slang::ast::RangeSelectExpression>();
      const int64_t elements = width / std::max<int64_t>(stride, 1);
      switch (rs.getSelectionKind()) {
        case slang::ast::RangeSelectionKind::Simple: {
          const auto left = try_eval_int(rs.left());
          const auto right = try_eval_int(rs.right());
          if (!left || !right) {
            return adrift(*r);
          }
          const auto lo = range.isDescending() ? std::min(*left, *right) - range.lower() : range.upper() - std::max(*left, *right);
          return narrow(*r, lo, lo, stride, width);
        }
        case slang::ast::RangeSelectionKind::IndexedUp: {
          const auto [lo, hi] = from(rs.left(), 0, elements - 1);
          return hi < lo ? narrow(*r, count, count, stride, 0) : narrow(*r, lo, hi, stride, width);
        }
        case slang::ast::RangeSelectionKind::IndexedDown: {
          const auto [lo, hi] = from(rs.left(), elements - 1, 0);
          return hi < lo ? narrow(*r, count, count, stride, 0) : narrow(*r, lo, hi, stride, width);
        }
      }
      return adrift(*r);
    }
    default: return std::nullopt;
  }
}

// `x = x;`, also `x[3:0] = x[3:0];`: a blocking store of what the variable has is no write, so a latch holds there.
bool Slang_context::keeps_value(const slang::ast::AssignmentExpression& e) {
  if (e.isNonBlocking() || e.isCompound() || e.timingControl != nullptr) {
    return false;
  }
  const auto* rhs = &e.right();
  while (rhs->kind == ExpressionKind::Call) {
    const auto& call = rhs->as<slang::ast::CallExpression>();
    if (!call.isSystemCall() || (call.getSubroutineName() != "$signed" && call.getSubroutineName() != "$unsigned") || call.arguments().size() != 1) {
      return false;
    }
    rhs = call.arguments()[0];
  }
  const auto to = reach_of(e.left());
  const auto from = reach_of(*rhs);
  return to && from && to->exact && from->exact && to->placed && from->placed && to->sym == from->sym && to->first == from->first && to->width == from->width
         && to->lo == from->lo && to->hi == from->hi;
}

// Can evaluating this do more than give a value?
static bool acts(const slang::ast::Expression& e) {
  bool found = false;
  auto visitor = slang::ast::makeVisitor([&](auto&, const slang::ast::AssignmentExpression&) { found = true; },
                                         [&](auto& self, const slang::ast::UnaryExpression& unary) {
                                           found = found || slang::ast::OpInfo::isLValue(unary.op);
                                           self.visitDefault(unary);
                                         },
                                         [&](auto& self, const slang::ast::CallExpression& call) {
                                           found = found || !call.isSystemCall();
                                           self.visitDefault(call);
                                         });
  e.visit(visitor);
  return found;
}

// The value of a condition that has one whatever its runtime operands are.
std::optional<bool> Slang_context::known_condition(const slang::ast::Expression& cond) {
  if (const auto value = try_eval(cond)) {
    if (!value->isInteger() || value->integer().hasUnknown()) {
      return std::nullopt;
    }
    return value->isTrue();
  }
  switch (cond.kind) {
    case ExpressionKind::Conversion: {
      const auto& operand = cond.as<slang::ast::ConversionExpression>().operand();
      return operand.type->isIntegral() && operand.type->getBitWidth() <= cond.type->getBitWidth() ? known_condition(operand) : std::nullopt;
    }
    case ExpressionKind::UnaryOp: {
      const auto& unary = cond.as<slang::ast::UnaryExpression>();
      if (unary.op != slang::ast::UnaryOperator::LogicalNot) {
        return std::nullopt;
      }
      const auto value = known_condition(unary.operand());
      return value ? std::optional(!*value) : std::nullopt;
    }
    case ExpressionKind::BinaryOp: {
      const auto& binary = cond.as<slang::ast::BinaryExpression>();
      const bool one_bit = binary.left().type->getBitWidth() == 1 && binary.right().type->getBitWidth() == 1;
      const bool both = binary.op == slang::ast::BinaryOperator::LogicalAnd || (one_bit && binary.op == slang::ast::BinaryOperator::BinaryAnd);
      const bool either = binary.op == slang::ast::BinaryOperator::LogicalOr || (one_bit && binary.op == slang::ast::BinaryOperator::BinaryOr);
      if (!both && !either) {
        return std::nullopt;
      }
      const auto left = known_condition(binary.left());
      const auto right = known_condition(binary.right());
      if ((left && *left == either && (!one_bit || right || !acts(binary.right()))) || (right && *right == either && (left || !acts(binary.left())))) {
        return either;
      }
      return left && right ? std::optional(both) : std::nullopt;
    }
    case ExpressionKind::ConditionalOp: {
      const auto& select = cond.as<slang::ast::ConditionalExpression>();
      const auto left = known_condition(select.left());
      const auto right = left ? known_condition(select.right()) : std::nullopt;
      return left == right ? left : std::nullopt;
    }
    default: return std::nullopt;
  }
}

// The arm that a constant selector picks: none is nullptr.
std::optional<const slang::ast::Statement*> Slang_context::known_case_arm(const slang::ast::CaseStatement& stmt) {
  const auto constant = [this](const slang::ast::Expression& e) {
    auto value = try_eval(e);
    return value && value->isInteger() && !value->integer().hasUnknown() ? std::move(value) : std::nullopt;
  };
  const auto value = stmt.condition == slang::ast::CaseStatementCondition::Normal ? constant(stmt.expr) : std::nullopt;
  if (!value) {
    return std::nullopt;
  }
  for (const auto& item : stmt.items) {
    for (const auto* e : item.expressions) {
      const auto choice = constant(*e);
      if (!choice) {
        return std::nullopt;
      }
      if (exactlyEqual(choice->integer(), value->integer())) {
        return item.stmt;
      }
    }
  }
  return stmt.defaultCase;
}

struct Slang_context::Bit_walk : public slang::ast::ASTVisitor<Bit_walk, slang::ast::VisitFlags::AllGood> {
  // Where control goes after a statement.
  enum class Flow : uint8_t { next, iteration, loop, away };  // the next one; `continue`; `break`; `return` or `disable`
  // The bits written for certain, by `=` (which later reads see) and by `<=`.
  using Frame = absl::flat_hash_map<std::pair<const slang::ast::ValueSymbol*, bool>, Bit_ranges>;

  Slang_context& ctx;
  Drive_map out;
  std::vector<Frame> frames;  // one per arm being walked
  Flow left = Flow::next;     // a path may have gone there, so what follows is not certain
  int maybe = 0;              // the same for a whole statement
  int vague = 0;
  int ticks;
  int64_t steps = 0;       // statements walked
  bool any_width = false;  // keep the constants of every integral variable, not only those of integers
  // Integers that a statement before this one gave a constant (`j = 2 * g; v[j] = ...`). They are locals of the
  // evaluator until something else writes them.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, slang::ConstantValue> settled;

  explicit Bit_walk(Slang_context& c) : ctx(c), frames(1), ticks(c.options_.unroll_limit) {}

  void settle(const slang::ast::ValueSymbol& sym, slang::ConstantValue value) {
    ctx.eval_ctx_->createLocal(&sym, value);
    settled.insert_or_assign(&sym, std::move(value));
  }
  void unsettle(const slang::ast::ValueSymbol& sym) {
    if (settled.erase(&sym) != 0) {
      ctx.eval_ctx_->deleteLocal(&sym);
    }
  }
  void resettle(const decltype(settled)& before) {  // back to an earlier state
    for (const auto& [sym, value] : settled) {
      ctx.eval_ctx_->deleteLocal(sym);
    }
    settled.clear();
    for (const auto& [sym, value] : before) {
      settle(*sym, value);
    }
  }

  Drive_map finish() {
    resettle({});
    sure(frames.front());
    for (const auto& [key, bits] : frames.front()) {
      out[key.first].always.add(bits);
    }
    return std::move(out);
  }

  static void add_edges(Drive_bits& all, const Bit_ranges& bits) {
    for (const auto& [lo, hi] : bits.at) {
      if (all.edges.size() < Drive_bits::kMaxEdges) {
        all.edges.insert({lo, hi});
      }
    }
  }
  // Every place where a write at a runtime position can start or end.
  static void add_edges(Drive_bits& all, const Bit_reach& reach) {
    if (!reach.placed || reach.step <= 0) {
      all.adrift = true;
      return;
    }
    for (const auto from : {reach.first, reach.first + reach.width}) {
      auto at = from < reach.lo ? from + (reach.lo - from + reach.step - 1) / reach.step * reach.step : from;
      for (; at <= std::min(reach.hi, reach.last + from - reach.first) && all.edges.size() < Drive_bits::kMaxEdges; at += reach.step) {
        all.edges.insert(at);
      }
    }
    all.edges.insert({reach.lo, reach.hi});
  }
  // What an arm writes for certain.
  void sure(const Frame& arm) {
    for (const auto& [key, bits] : arm) {
      auto& least = out[key.first].least;
      least = least == 0 ? bits.count() : std::min(least, bits.count());
    }
  }

  // ── reads and writes ──────────────────────────────────────────────────────
  void read(const slang::ast::ValueSymbol& sym, Bit_ranges bits, bool exact) {
    if (const auto it = out.find(&sym); it != out.end()) {
      auto& all = it->second;
      all.looks_back = all.looks_back || (!all.delayed && (bits.overlaps(all.fixed) || bits.overlaps(all.moving)));
    }
    for (const auto& frame : frames) {
      if (const auto it = frame.find({&sym, false}); it != frame.end()) {
        bits.remove(it->second);
      }
    }
    if (!bits.empty()) {
      auto& all = out[&sym];
      (exact ? all.reads : all.scans).add(bits);
    }
  }
  void write(const slang::ast::ValueSymbol& sym, const Bit_ranges& bits, bool exact, bool nonblocking, bool certain = true) {
    if (bits.empty()) {
      return;
    }
    unsettle(sym);
    auto& all = out[&sym];
    all.delayed = all.delayed || nonblocking;
    all.looks_back = all.looks_back || (vague > 0 && !nonblocking && (all.reads.overlaps(bits) || all.scans.overlaps(bits)));  // in the next iteration
    (exact ? all.fixed : all.moving).add(bits);
    if (exact) {
      add_edges(all, bits);
    }
    all.vague = all.vague || vague > 0;
    if (exact && certain && maybe == 0 && left == Flow::next) {
      frames.back()[{&sym, nonblocking}].add(bits);
    } else if (exact) {
      // After a path that may have left (`break`), these can be the only bits that the others write.
      all.least = all.least == 0 ? bits.count() : std::min(all.least, bits.count());
    }
  }
  void write_whole(const slang::ast::ValueSymbol& sym, bool exact = true, bool nonblocking = false) {
    Bit_ranges bits;
    bits.add(0, bit_layout_type(sym.getType()) ? ctx.tinfo(sym.getType()).bits : 1);
    write(sym, bits, exact, nonblocking);
  }
  bool loop_value(const slang::ast::ValueSymbol& sym) const { return ctx.eval_ctx_ && !settled.contains(&sym) && ctx.eval_ctx_->findLocal(&sym) != nullptr; }

  // The indices along a chain of selects.
  void selectors(const slang::ast::Expression& e) {
    switch (e.kind) {
      case ExpressionKind::Conversion   : selectors(e.as<slang::ast::ConversionExpression>().operand()); return;
      case ExpressionKind::MemberAccess : selectors(e.as<slang::ast::MemberAccessExpression>().value()); return;
      case ExpressionKind::ElementSelect: {
        const auto& select = e.as<slang::ast::ElementSelectExpression>();
        select.selector().visit(*this);
        selectors(select.value());
        return;
      }
      case ExpressionKind::RangeSelect: {
        const auto& select = e.as<slang::ast::RangeSelectExpression>();
        select.left().visit(*this);
        select.right().visit(*this);
        selectors(select.value());
        return;
      }
      default: return;
    }
  }
  template <typename T>
  void chain(const T& e) {
    const auto reach = ctx.reach_of(e);
    if (!reach) {
      visitDefault(e);
      return;
    }
    selectors(e);
    if (!loop_value(*reach->sym)) {
      Bit_ranges bits;
      bits.add(reach->lo, reach->hi);
      read(*reach->sym, std::move(bits), reach->exact);
    }
  }
  void target(const slang::ast::Expression& e, bool nonblocking) {
    switch (e.kind) {
      case ExpressionKind::Concatenation:
        for (const auto* op : e.as<slang::ast::ConcatenationExpression>().operands()) {
          target(*op, nonblocking);
        }
        return;
      case ExpressionKind::SimpleAssignmentPattern:
        for (const auto* op : e.as<slang::ast::SimpleAssignmentPatternExpression>().elements()) {
          target(slang_release::output_target(*op), nonblocking);
        }
        return;
      default: break;
    }
    if (const auto reach = ctx.reach_of(e)) {
      selectors(e);
      if (!loop_value(*reach->sym)) {
        Bit_ranges bits;
        bits.add(reach->lo, reach->hi);
        write(*reach->sym, bits, reach->exact, nonblocking);
        if (!reach->exact && !bits.empty()) {
          add_edges(out[reach->sym], *reach);
        }
      }
      return;
    }
    if (e.kind == ExpressionKind::Conversion) {
      target(e.as<slang::ast::ConversionExpression>().operand(), nonblocking);
      return;
    }
    // Some other form (a streaming concatenation): it can write any of the variables in it.
    auto any = slang::ast::makeVisitor([&](auto&, const slang::ast::ValueExpressionBase& value) {
      write_whole(value.symbol, /*exact=*/false, nonblocking);
      if (const auto it = out.find(&value.symbol); it != out.end()) {
        it->second.adrift = true;
      }
    });
    e.visit(any);
  }

  // ── expressions ───────────────────────────────────────────────────────────
  void handle(const slang::ast::ElementSelectExpression& e) { chain(e); }
  void handle(const slang::ast::RangeSelectExpression& e) { chain(e); }
  void handle(const slang::ast::MemberAccessExpression& e) { chain(e); }
  void handle(const slang::ast::NamedValueExpression& e) { chain(e); }
  void handle(const slang::ast::HierarchicalValueExpression& e) { chain(e); }
  void handle(const slang::ast::AssignmentExpression& e) {
    if (e.isCompound()) {
      e.left().visit(*this);
    }
    e.right().visit(*this);
    auto value = e.isNonBlocking() ? std::nullopt : stored(e.left(), e, e.isCompound() ? nullptr : &e.right());
    step(e.left(), e);
    target(e.left(), e.isNonBlocking());
    if (value) {
      settle(e.left().as<slang::ast::NamedValueExpression>().symbol, std::move(*value));
    }
  }
  // The body of a loop writes the loop's counter.
  void step(const slang::ast::Expression& lhs, const slang::ast::Expression& e) {
    if (lhs.kind == ExpressionKind::NamedValue && loop_value(lhs.as<slang::ast::NamedValueExpression>().symbol)) {
      ctx.try_eval(e);
    }
  }
  // The constant that `e` (`v = value`, `v += 1` or `v++`) stores in the whole of a variable.
  std::optional<slang::ConstantValue> stored(const slang::ast::Expression& lhs, const slang::ast::Expression& e, const slang::ast::Expression* value) {
    if (maybe != 0 || left != Flow::next || !ctx.eval_ctx_ || lhs.kind != ExpressionKind::NamedValue
        || !(lhs.type->isPredefinedInteger() || (any_width && lhs.type->isIntegral()))) {
      return std::nullopt;
    }
    const auto& sym = lhs.as<slang::ast::NamedValueExpression>().symbol;
    if (loop_value(sym) || (value == nullptr && !settled.contains(&sym))) {
      return std::nullopt;
    }
    auto result = value != nullptr ? ctx.try_eval(*value) : std::nullopt;
    if (value == nullptr && ctx.try_eval(e)) {
      result = *ctx.eval_ctx_->findLocal(&sym);
    }
    return result && result->isInteger() && !result->integer().hasUnknown() ? std::move(result) : std::nullopt;
  }
  void handle(const slang::ast::UnaryExpression& e) {
    e.operand().visit(*this);
    if (slang::ast::OpInfo::isLValue(e.op)) {
      auto value = stored(e.operand(), e, nullptr);
      step(e.operand(), e);
      target(e.operand(), false);
      if (value) {
        settle(e.operand().as<slang::ast::NamedValueExpression>().symbol, std::move(*value));
      }
    }
  }
  void handle(const slang::ast::ConditionalExpression& e) {
    if (e.conditions.size() == 1 && e.conditions.front().pattern == nullptr) {
      if (const auto known = ctx.known_condition(*e.conditions.front().expr)) {
        (*known ? e.left() : e.right()).visit(*this);
        return;
      }
    }
    visitDefault(e);
  }
  void handle(const slang::ast::CallExpression& e) {
    std::vector<const slang::ast::Expression*> outputs;
    for (const auto* arg : e.arguments()) {
      if (arg != nullptr && arg->kind == ExpressionKind::Assignment) {
        outputs.push_back(&arg->as<slang::ast::AssignmentExpression>().left());
      } else if (arg != nullptr) {
        arg->visit(*this);
      }
    }
    if (!e.isSystemCall()) {
      // Its body reads and writes variables outside it, and the values of `inout` arguments.
      const auto& sub = *std::get<0>(e.subroutine);
      const auto here = settled;
      resettle({});  // what is kept about the subroutine is for every call
      ctx.drive_map(sub);
      resettle(here);
      for (size_t i = 0; i < e.arguments().size() && i < sub.getArguments().size(); ++i) {
        const auto* arg = e.arguments()[i];
        if (sub.getArguments()[i]->direction != slang::ast::ArgumentDirection::Out && arg != nullptr && arg->kind == ExpressionKind::Assignment) {
          arg->as<slang::ast::AssignmentExpression>().left().visit(*this);
        }
      }
      for (const auto& [sym, bits] : ctx.drive_map(sub)) {
        read(*sym, bits.reads, true);
        read(*sym, bits.scans, false);
        vague += bits.vague ? 1 : 0;
        write(*sym, bits.always, true, false);
        write(*sym, bits.fixed, true, false, /*certain=*/false);
        write(*sym, bits.moving, false, false);
        vague -= bits.vague ? 1 : 0;
        if (!bits.moving.empty()) {
          auto& all = out[sym];
          all.edges.insert(bits.edges.begin(), bits.edges.end());
          all.adrift = all.adrift || bits.adrift;
        }
        if (bits.least != 0) {
          auto& all = out[sym];
          all.edges.insert(bits.edges.begin(), bits.edges.end());
          all.least = all.least == 0 ? bits.least : std::min(all.least, bits.least);
        }
        if (bits.looks_back) {
          out[sym].looks_back = true;
        }
      }
    }
    for (const auto* output : outputs) {
      target(*output, false);
    }
  }

  // ── statements ────────────────────────────────────────────────────────────
  Flow arms(const std::vector<const slang::ast::Statement*>& list, bool complete) {
    const auto before = left;
    auto after = before;
    std::vector<Frame> done;
    std::vector<Flow> ends;
    const auto start = settled;
    absl::flat_hash_set<const slang::ast::ValueSymbol*> changed;
    for (const auto* arm : list) {
      frames.emplace_back();
      left = before;
      ends.push_back(arm != nullptr ? run(*arm) : Flow::next);
      after = std::max({after, left, ends.back()});
      sure(frames.back());
      done.push_back(std::move(frames.back()));
      frames.pop_back();
      if (!start.empty() || !settled.empty()) {
        for (const auto& [sym, value] : start) {
          if (const auto it = settled.find(sym); it == settled.end() || it->second != value) {
            changed.insert(sym);
          }
        }
        resettle(start);
      }
    }
    for (const auto* sym : changed) {
      unsettle(*sym);
    }
    left = before;
    if (list.empty()) {
      return Flow::next;
    }
    if (complete) {
      for (auto& [key, bits] : done.front()) {
        for (size_t i = 1; i < done.size() && !bits.empty(); ++i) {
          const auto it = done[i].find(key);
          bits.keep(it == done[i].end() ? Bit_ranges{} : it->second);
        }
        if (!bits.empty()) {
          frames.back()[key].add(bits);
        }
      }
      if (std::ranges::all_of(ends, [&](Flow f) { return f == ends.front(); }) && ends.front() != Flow::next) {
        return ends.front();
      }
    }
    left = after;
    return Flow::next;
  }

  // `body` run by a loop of its own; what it returns is where control goes after the loop.
  template <typename F>
  Flow in_loop(const F& body) {
    const auto outer = std::exchange(left, Flow::next);
    maybe += outer != Flow::next ? 1 : 0;
    const auto end = body();
    maybe -= outer != Flow::next ? 1 : 0;
    left = std::max(outer, left == Flow::away ? Flow::away : Flow::next);
    return end == Flow::away ? Flow::away : Flow::next;
  }

  // A loop whose iterations are not known: any number of them, with any value of the variables it steps.
  Flow rough(const slang::ast::Statement& body) {
    std::vector<std::pair<const slang::ast::ValueSymbol*, slang::ConstantValue>> stepped;
    const auto unbind = [&](const slang::ast::Expression& e) {
      const auto reach = ctx.reach_of(e);
      if (reach) {
        unsettle(*reach->sym);
      }
      if (reach && loop_value(*reach->sym)) {
        stepped.emplace_back(reach->sym, *ctx.eval_ctx_->findLocal(reach->sym));
        ctx.eval_ctx_->deleteLocal(reach->sym);
      }
    };
    auto scan = slang::ast::makeVisitor(
        [&](auto& visitor, const slang::ast::AssignmentExpression& e) {
          unbind(e.left());
          visitor.visitDefault(e);
        },
        [&](auto& visitor, const slang::ast::UnaryExpression& e) {
          if (slang::ast::OpInfo::isLValue(e.op)) {
            unbind(e.operand());
          }
          visitor.visitDefault(e);
        });
    body.visit(scan);
    ++maybe;
    ++vague;
    in_loop([&] { return run(body); });
    --vague;
    --maybe;
    for (auto& [sym, value] : stepped) {
      ctx.eval_ctx_->createLocal(sym, std::move(value));
    }
    return Flow::next;
  }

  Flow for_loop(const slang::ast::ForLoopStatement& loop) {
    std::vector<const slang::ast::ValueSymbol*> bound;
    std::vector<const slang::ast::ValueSymbol*> outlive;
    bool known = ctx.eval_ctx_ && loop.stopExpr != nullptr;
    const auto bind = [&](const slang::ast::ValueSymbol& sym, const slang::ast::Expression* init) {
      auto value = known && init != nullptr ? ctx.try_eval(*init) : std::nullopt;
      known = value.has_value();
      unsettle(sym);
      if (known) {
        ctx.eval_ctx_->createLocal(&sym, std::move(*value));
        bound.push_back(&sym);
      }
    };
    for (const auto* var : loop.loopVars) {
      bind(*var, var->getInitializer());
    }
    if (loop.loopVars.empty()) {
      for (const auto* init : loop.initializers) {
        const auto* assign = init->as_if<slang::ast::AssignmentExpression>();
        if (assign != nullptr && assign->left().kind == ExpressionKind::NamedValue) {
          const auto& sym = assign->left().as<slang::ast::NamedValueExpression>().symbol;
          bind(sym, &assign->right());
          outlive.push_back(&sym);
        } else {
          known = known && ctx.try_eval(*init);
        }
      }
    }
    auto end = Flow::next;
    if (known) {
      end = in_loop([&] {
        while (true) {
          const auto stop = ctx.try_eval(*loop.stopExpr);
          if (!stop || --ticks < 0) {
            known = false;
            return Flow::next;
          }
          if (!stop->isTrue()) {
            return Flow::next;
          }
          const auto flow = run(loop.body);
          if (flow == Flow::loop || flow == Flow::away) {
            return flow;
          }
          left = left == Flow::iteration ? Flow::next : left;
          for (const auto* step : loop.steps) {
            if (!ctx.try_eval(*step)) {
              known = false;
              return Flow::next;
            }
          }
        }
      });
    }
    for (const auto* sym : bound) {
      ctx.eval_ctx_->deleteLocal(sym);
    }
    if (!known) {
      end = rough(loop.body);
    }
    for (const auto* sym : outlive) {
      write_whole(*sym);  // the counter keeps its last value
    }
    return end;
  }

  Flow foreach_loop(const slang::ast::ForeachLoopStatement& loop) {
    if (!ctx.eval_ctx_ || std::ranges::any_of(loop.loopDims, [](const auto& dim) { return !dim.range; })) {
      return rough(loop.body);
    }
    bool known = true;
    const auto recurse = [&](const auto& self, size_t level) -> Flow {
      if (level == loop.loopDims.size()) {
        const auto flow = run(loop.body);
        left = left == Flow::iteration ? Flow::next : left;
        return flow == Flow::iteration ? Flow::next : flow;
      }
      const auto& dim = loop.loopDims[level];
      if (dim.loopVar == nullptr) {
        return self(self, level + 1);
      }
      ctx.eval_ctx_->createLocal(dim.loopVar);
      auto flow = Flow::next;
      const int32_t step = dim.range->isDescending() ? -1 : 1;
      for (int32_t i = dim.range->left; dim.range->containsPoint(i) && flow == Flow::next && known; i += step) {
        known = --ticks >= 0;
        *ctx.eval_ctx_->findLocal(dim.loopVar) = slang::SVInt(32, static_cast<uint64_t>(i), true);
        flow = self(self, level + 1);
      }
      ctx.eval_ctx_->deleteLocal(dim.loopVar);
      return flow;
    };
    const auto end = in_loop([&] { return recurse(recurse, 0); });
    return known ? end : rough(loop.body);
  }

  Flow case_of(const slang::ast::CaseStatement& stmt) {
    if (const auto arm = ctx.known_case_arm(stmt)) {
      return *arm != nullptr ? run(**arm) : Flow::next;
    }
    stmt.expr.visit(*this);
    std::vector<const slang::ast::Statement*> list;
    for (const auto& item : stmt.items) {
      for (const auto* e : item.expressions) {
        e->visit(*this);
      }
      list.push_back(item.stmt);
    }
    if (stmt.defaultCase != nullptr) {
      list.push_back(stmt.defaultCase);
    }
    return arms(list, stmt.defaultCase != nullptr || ctx.case_is_exhaustive(stmt));
  }

  Flow run(const slang::ast::Statement& stmt) {
    ++steps;
    switch (stmt.kind) {
      case StatementKind::Empty:
      case StatementKind::ConcurrentAssertion: return Flow::next;
      case StatementKind::List:
        for (const auto* sub : stmt.as<slang::ast::StatementList>().list) {
          if (const auto flow = run(*sub); flow != Flow::next) {
            return flow;
          }
        }
        return Flow::next;
      case StatementKind::Block:
        if (stmt.as<slang::ast::BlockStatement>().blockKind == slang::ast::StatementBlockKind::Sequential) {
          return run(stmt.as<slang::ast::BlockStatement>().body);
        }
        break;
      case StatementKind::Timed              : return run(stmt.as<slang::ast::TimedStatement>().stmt);
      case StatementKind::ExpressionStatement: {
        const auto& expr = stmt.as<slang::ast::ExpressionStatement>().expr;
        if (const auto* assign = expr.as_if<slang::ast::AssignmentExpression>(); assign == nullptr || !ctx.keeps_value(*assign)) {
          expr.visit(*this);
        }
        return Flow::next;
      }
      case StatementKind::VariableDeclaration: {
        const auto& var = stmt.as<slang::ast::VariableDeclStatement>().symbol;
        if (const auto* init = var.getInitializer(); init != nullptr && var.lifetime == slang::ast::VariableLifetime::Automatic) {
          init->visit(*this);
          write_whole(var);
        }
        return Flow::next;
      }
      case StatementKind::Return:
        if (const auto* value = stmt.as<slang::ast::ReturnStatement>().expr) {
          value->visit(*this);
        }
        return Flow::away;
      case StatementKind::Disable    : return Flow::away;
      case StatementKind::Break      : return Flow::loop;
      case StatementKind::Continue   : return Flow::iteration;
      case StatementKind::Conditional: {
        const auto& cond = stmt.as<slang::ast::ConditionalStatement>();
        if (const auto known = ctx.const_cond_value(cond)) {
          return *known ? run(cond.ifTrue) : cond.ifFalse != nullptr ? run(*cond.ifFalse) : Flow::next;
        }
        for (const auto& c : cond.conditions) {
          c.expr->visit(*this);
        }
        return arms({&cond.ifTrue, cond.ifFalse}, true);
      }
      case StatementKind::Case       : return case_of(stmt.as<slang::ast::CaseStatement>());
      case StatementKind::ForLoop    : return for_loop(stmt.as<slang::ast::ForLoopStatement>());
      case StatementKind::ForeachLoop: return foreach_loop(stmt.as<slang::ast::ForeachLoopStatement>());
      case StatementKind::RepeatLoop : {
        const auto& loop = stmt.as<slang::ast::RepeatLoopStatement>();
        const auto count = ctx.try_eval_int(loop.count);
        loop.count.visit(*this);
        if (count && *count <= 0) {
          return Flow::next;
        }
        bool known = count.has_value();
        const auto end = !known ? Flow::next : in_loop([&] {
          auto flow = Flow::next;
          bool same = false;  // a pass from the state it left does the same again
          for (int64_t i = 0; i < *count && (i < 2 || !same) && flow != Flow::loop && flow != Flow::away; ++i) {
            known = --ticks >= 0;
            if (!known) {
              return Flow::next;
            }
            const auto before = settled;
            left = left == Flow::iteration ? Flow::next : left;
            flow = run(loop.body);
            same = settled == before;
          }
          return flow;
        });
        return known ? end : rough(loop.body);
      }
      case StatementKind::WhileLoop: {
        const auto& loop = stmt.as<slang::ast::WhileLoopStatement>();
        loop.cond.visit(*this);
        return ctx.known_condition(loop.cond) == std::optional(false) ? Flow::next : rough(loop.body);
      }
      case StatementKind::DoWhileLoop: {
        const auto& loop = stmt.as<slang::ast::DoWhileLoopStatement>();
        rough(loop.body);
        loop.cond.visit(*this);
        return Flow::next;
      }
      case StatementKind::ForeverLoop       : return rough(stmt.as<slang::ast::ForeverLoopStatement>().body);
      case StatementKind::ImmediateAssertion: {
        const auto& check = stmt.as<slang::ast::ImmediateAssertionStatement>();
        check.cond.visit(*this);
        return arms({check.ifTrue, check.ifFalse}, true);
      }
      default: break;
    }
    ++maybe;
    ++vague;
    stmt.visit(*this);
    --vague;
    --maybe;
    return Flow::next;
  }
};

// The expressions that decide each write of a process: whether and where it happens, and what it stores.
struct Slang_context::Cause_scan : public slang::ast::ASTVisitor<Cause_scan, slang::ast::VisitFlags::AllGood> {
  using Exprs = std::vector<const slang::ast::Expression*>;
  struct Source_order {
    bool operator()(const slang::ast::ValueSymbol* a, const slang::ast::ValueSymbol* b) const { return sym_emit_less(a, b); }
  };
  using Outside = std::map<const slang::ast::ValueSymbol*, Bit_ranges, Source_order>;
  struct Cause {
    Exprs where;
    Exprs what;
  };
  Slang_context& ctx;
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Cause> causes;
  Exprs control;        // of the statements around this one
  Exprs jumps;          // of each `break`, `continue`, `return` and `disable`: they decide what follows
  bool opaque = false;  // something here is not modelled

  explicit Cause_scan(Slang_context& c) : ctx(c) {}

  void record(const slang::ast::Expression& lhs, const slang::ast::Expression* value) {
    const slang::ast::Expression* e = &lhs;
    if (e->kind == ExpressionKind::Concatenation) {
      for (const auto* op : e->as<slang::ast::ConcatenationExpression>().operands()) {
        record(*op, value);
      }
      return;
    }
    Exprs where = control;
    while (true) {
      if (e->kind == ExpressionKind::Conversion) {
        e = &e->as<slang::ast::ConversionExpression>().operand();
      } else if (e->kind == ExpressionKind::MemberAccess) {
        e = &e->as<slang::ast::MemberAccessExpression>().value();
      } else if (e->kind == ExpressionKind::ElementSelect) {
        where.push_back(&e->as<slang::ast::ElementSelectExpression>().selector());
        e = &e->as<slang::ast::ElementSelectExpression>().value();
      } else if (e->kind == ExpressionKind::RangeSelect) {
        where.push_back(&e->as<slang::ast::RangeSelectExpression>().left());
        where.push_back(&e->as<slang::ast::RangeSelectExpression>().right());
        e = &e->as<slang::ast::RangeSelectExpression>().value();
      } else {
        break;
      }
    }
    if (e->kind != ExpressionKind::NamedValue) {
      opaque = true;
      return;
    }
    auto& cause = causes[&e->as<slang::ast::NamedValueExpression>().symbol];
    cause.where.insert(cause.where.end(), where.begin(), where.end());
    cause.what.push_back(value);
  }

  void handle(const slang::ast::AssignmentExpression& e) {
    opaque |= e.isNonBlocking() || e.timingControl != nullptr;
    e.right().visit(*this);
    if (e.isCompound()) {
      record(e.left(), &e.left());
    }
    record(e.left(), &e.right());
  }
  void handle(const slang::ast::UnaryExpression& e) {
    if (slang::ast::OpInfo::isLValue(e.op)) {
      record(e.operand(), &e.operand());
    }
    visitDefault(e);
  }
  void handle(const slang::ast::CallExpression& e) {
    if (e.isSystemCall()) {
      const auto name = e.getSubroutineName();
      opaque |= e.arguments().empty() || name.starts_with("$random") || name.starts_with("$urandom");
    } else {
      const auto& sub = *std::get<0>(e.subroutine);
      opaque |= sub.getReturnType().isVoid()
                || std::ranges::any_of(sub.getArguments(), [](const auto* arg) { return arg->direction != slang::ast::ArgumentDirection::In; })
                || std::ranges::any_of(ctx.drive_map(sub), [](const auto& entry) { return !entry.second.written().empty(); });
    }
    visitDefault(e);
  }
  template <typename F>
  void under(const Exprs& conditions, const F& body) {
    const auto outer = control.size();
    control.insert(control.end(), conditions.begin(), conditions.end());
    body();
    control.resize(outer);
  }
  void handle(const slang::ast::ConditionalStatement& s) {
    Exprs conditions;
    for (const auto& c : s.conditions) {
      opaque |= c.pattern != nullptr;
      c.expr->visit(*this);
      conditions.push_back(c.expr);
    }
    under(conditions, [&] {
      s.ifTrue.visit(*this);
      if (s.ifFalse != nullptr) {
        s.ifFalse->visit(*this);
      }
    });
  }
  void handle(const slang::ast::CaseStatement& s) {
    Exprs conditions{&s.expr};
    for (const auto& item : s.items) {
      conditions.insert(conditions.end(), item.expressions.begin(), item.expressions.end());
    }
    for (const auto* e : conditions) {
      e->visit(*this);
    }
    under(conditions, [&] {
      for (const auto& item : s.items) {
        item.stmt->visit(*this);
      }
      if (s.defaultCase != nullptr) {
        s.defaultCase->visit(*this);
      }
    });
  }
  void handle(const slang::ast::ForLoopStatement& s) {
    opaque |= s.stopExpr == nullptr;
    for (const auto* var : s.loopVars) {
      if (const auto* init = var->getInitializer()) {
        init->visit(*this);
        causes[var].what.push_back(init);
      }
    }
    for (const auto* init : s.initializers) {
      init->visit(*this);
    }
    under(opaque ? Exprs{} : Exprs{s.stopExpr}, [&] {
      for (const auto* step : s.steps) {
        step->visit(*this);
      }
      s.body.visit(*this);
    });
  }
  void handle(const slang::ast::ForeachLoopStatement& s) {
    for (const auto& dim : s.loopDims) {
      opaque |= !dim.range;
      if (dim.loopVar != nullptr) {
        causes.try_emplace(dim.loopVar);
      }
    }
    s.body.visit(*this);
  }
  void handle(const slang::ast::RepeatLoopStatement& s) {
    s.count.visit(*this);
    under({&s.count}, [&] { s.body.visit(*this); });
  }
  void handle(const slang::ast::WhileLoopStatement& s) {
    s.cond.visit(*this);
    under({&s.cond}, [&] { s.body.visit(*this); });
  }
  void handle(const slang::ast::DoWhileLoopStatement& s) {
    s.cond.visit(*this);
    under({&s.cond}, [&] { s.body.visit(*this); });
  }
  void handle(const slang::ast::ImmediateAssertionStatement& s) {
    s.cond.visit(*this);
    under({&s.cond}, [&] {
      for (const auto* action : {s.ifTrue, s.ifFalse}) {
        if (action != nullptr) {
          action->visit(*this);
        }
      }
    });
  }
  void handle(const slang::ast::VariableDeclStatement& s) {
    if (const auto* init = s.symbol.getInitializer()) {
      opaque |= s.symbol.lifetime != slang::ast::VariableLifetime::Automatic;
      init->visit(*this);
      causes[&s.symbol].what.push_back(init);
    }
  }
  void jump() { jumps.insert(jumps.end(), control.begin(), control.end()); }
  void handle(const slang::ast::BreakStatement&) { jump(); }
  void handle(const slang::ast::ContinueStatement&) { jump(); }
  void handle(const slang::ast::ReturnStatement&) { jump(); }
  void handle(const slang::ast::DisableStatement&) { jump(); }
  void handle(const slang::ast::BlockStatement& s) {
    opaque |= s.blockKind != slang::ast::StatementBlockKind::Sequential;
    visitDefault(s);
  }
  void handle(const slang::ast::WaitStatement&) { opaque = true; }
  void handle(const slang::ast::WaitForkStatement&) { opaque = true; }
  void handle(const slang::ast::WaitOrderStatement&) { opaque = true; }
  void handle(const slang::ast::EventTriggerStatement&) { opaque = true; }
  void handle(const slang::ast::ProceduralAssignStatement&) { opaque = true; }
  void handle(const slang::ast::ProceduralDeassignStatement&) { opaque = true; }
  void handle(const slang::ast::RandCaseStatement&) { opaque = true; }
  void handle(const slang::ast::RandSequenceStatement&) { opaque = true; }
  void handle(const slang::ast::PatternCaseStatement&) { opaque = true; }

  // The bits from outside the process that decide which bits of `sym` it writes. None when that is not known, or when
  // there are more than `limit`.
  std::optional<Outside> deciders(const slang::ast::ValueSymbol& sym, const Drive_map& writes, int64_t limit) const {
    const auto start = causes.find(&sym);
    if (opaque || start == causes.end()) {
      return std::nullopt;
    }
    Outside outside;
    absl::flat_hash_set<const slang::ast::ValueSymbol*> seen;
    absl::flat_hash_set<const slang::ast::Expression*> asked;
    Exprs work = start->second.where;
    work.insert(work.end(), jumps.begin(), jumps.end());
    bool known = true;
    const auto note = [&](const slang::ast::ValueSymbol& s, const Bit_ranges& bits) {
      if (s.kind == SymbolKind::Parameter || s.kind == SymbolKind::EnumValue || s.kind == SymbolKind::Specparam) {
        return;  // a constant
      }
      const auto own = causes.find(&s);
      if (own == causes.end()) {
        known = known && s.getType().isIntegral();
        outside[&s].add(bits);
        return;
      }
      if (!seen.insert(&s).second) {
        return;
      }
      // Read before it is written: what an earlier run left there, or another driver.
      if (const auto it = writes.find(&s); it != writes.end() && !(it->second.reads.empty() && it->second.scans.empty())) {
        known = known && s.getType().isIntegral();
        outside[&s].add(it->second.reads);
        outside[&s].add(it->second.scans);
      }
      work.insert(work.end(), own->second.where.begin(), own->second.where.end());
      work.insert(work.end(), own->second.what.begin(), own->second.what.end());
    };
    // Reads one expression. Of a selected variable only the selected bits count, and its indices.
    const std::function<void(const slang::ast::Expression&)> read = [&](const slang::ast::Expression& e) {
      auto visitor = slang::ast::makeVisitor(
          [&](auto&, const slang::ast::NamedValueExpression& value) {
            if (const auto reach = ctx.reach_of(value)) {
              Bit_ranges bits;
              bits.add(reach->lo, reach->hi);
              note(*reach->sym, bits);
            }
          },
          [&](auto&, const slang::ast::HierarchicalValueExpression&) { known = false; },
          [&](auto& self, const slang::ast::CallExpression& call) {
            if (!call.isSystemCall()) {
              for (const auto& [s, bits] : ctx.drive_map(*std::get<0>(call.subroutine))) {
                auto all = bits.reads;
                all.add(bits.scans);
                note(*s, all);
              }
            }
            self.visitDefault(call);
          },
          [&](auto&, const slang::ast::ElementSelectExpression& part) { read_part(part, note, read); },
          [&](auto&, const slang::ast::RangeSelectExpression& part) { read_part(part, note, read); },
          [&](auto&, const slang::ast::MemberAccessExpression& part) { read_part(part, note, read); });
      e.visit(visitor);
    };
    while (!work.empty() && known) {
      const auto* e = work.back();
      work.pop_back();
      if (asked.insert(e).second) {
        read(*e);
      }
    }
    int64_t total = 0;
    for (const auto& [s, bits] : outside) {
      for (const auto& [lo, hi] : bits.at) {
        total += hi - lo;
      }
    }
    return known && total <= limit ? std::optional(std::move(outside)) : std::nullopt;
  }

  template <typename Note, typename Read>
  void read_part(const slang::ast::Expression& e, const Note& note, const Read& read) const {
    const auto reach = ctx.reach_of(e);
    if (!reach) {
      auto rest = slang::ast::makeVisitor([&](auto&, const slang::ast::ValueExpressionBase& value) { read(value); });
      e.visit(rest);
      return;
    }
    Bit_ranges bits;
    bits.add(reach->lo, reach->hi);
    note(*reach->sym, bits);
    const auto* at = &e;
    while (true) {
      if (at->kind == ExpressionKind::Conversion) {
        at = &at->as<slang::ast::ConversionExpression>().operand();
      } else if (at->kind == ExpressionKind::MemberAccess) {
        at = &at->as<slang::ast::MemberAccessExpression>().value();
      } else if (at->kind == ExpressionKind::ElementSelect) {
        read(at->as<slang::ast::ElementSelectExpression>().selector());
        at = &at->as<slang::ast::ElementSelectExpression>().value();
      } else if (at->kind == ExpressionKind::RangeSelect) {
        read(at->as<slang::ast::RangeSelectExpression>().left());
        read(at->as<slang::ast::RangeSelectExpression>().right());
        at = &at->as<slang::ast::RangeSelectExpression>().value();
      } else {
        return;
      }
    }
  }
};

absl::flat_hash_set<const slang::ast::ValueSymbol*> Slang_context::stateless_writes(const slang::ast::ProceduralBlockSymbol& pbs,
                                                                                    const std::vector<const slang::ast::ValueSymbol*>& syms) {
  static constexpr int64_t kMaxBits = 8;
  static constexpr int64_t kMaxSteps = int64_t{1} << 19;  // statements walked for one process
  absl::flat_hash_set<const slang::ast::ValueSymbol*> result;
  if (syms.empty() || !eval_ctx_) {
    return result;
  }
  const auto& writes = drive_map(pbs);
  Cause_scan scan(*this);
  pbs.getBody().visit(scan);
  int64_t left = kMaxSteps;
  std::vector<std::pair<Cause_scan::Outside, std::vector<const slang::ast::ValueSymbol*>>> groups;
  absl::flat_hash_map<std::string, size_t> group_of;
  for (const auto* sym : syms) {
    auto outside = scan.deciders(*sym, writes, kMaxBits);
    if (!outside) {
      continue;
    }
    if (outside->empty()) {
      result.insert(sym);
      continue;
    }
    std::string key;
    for (const auto& [s, bits] : *outside) {
      absl::StrAppend(&key, reinterpret_cast<uintptr_t>(s));
      for (const auto& [lo, hi] : bits.at) {
        absl::StrAppend(&key, ":", lo, "-", hi);
      }
      absl::StrAppend(&key, ";");
    }
    const auto [it, fresh] = group_of.try_emplace(key, groups.size());
    if (fresh) {
      groups.emplace_back(std::move(*outside), std::vector<const slang::ast::ValueSymbol*>{});
    }
    groups[it->second].second.push_back(sym);
  }
  // Each value of the deciding bits in turn: every one has to write all the bits that some value writes.
  for (auto& [outside, open] : groups) {
    int64_t count = 0;
    for (const auto& [s, bits] : outside) {
      for (const auto& [lo, hi] : bits.at) {
        count += hi - lo;
      }
    }
    for (uint64_t value = 0; value < (uint64_t{1} << count) && !open.empty(); ++value) {
      Bit_walk walk(*this);
      walk.any_width = true;
      auto rest = value;
      for (const auto& [s, bits] : outside) {
        const auto& type = s->getType();
        auto pattern = slang::SVInt::createFillX(type.getBitWidth(), type.isSigned());
        for (const auto& [lo, hi] : bits.at) {
          for (auto bit = lo; bit < hi; ++bit, rest >>= 1) {
            pattern.set(static_cast<int32_t>(bit), static_cast<int32_t>(bit), slang::SVInt(1, rest & 1, false));
          }
        }
        walk.settle(*s, std::move(pattern));
      }
      walk.run(pbs.getBody());
      left -= walk.steps;
      const auto now = walk.finish();
      std::erase_if(open, [&](const auto* sym) {
        const auto it = now.find(sym);
        return left < 0 || it == now.end() || !it->second.always.covers(writes.at(sym).written());
      });
    }
    result.insert(open.begin(), open.end());
  }
  return result;
}

const Slang_context::Drive_map& Slang_context::drive_map(const slang::ast::Symbol& driver) {
  const auto [it, fresh] = drive_maps_.try_emplace(&driver);
  if (!fresh) {
    return it->second;  // a recursive subroutine: empty until its walk ends
  }
  auto& result = it->second;  // stays in place when others are added
  Bit_walk walk(*this);
  switch (driver.kind) {
    case SymbolKind::ProceduralBlock : walk.run(driver.as<slang::ast::ProceduralBlockSymbol>().getBody()); break;
    case SymbolKind::ContinuousAssign: driver.as<slang::ast::ContinuousAssignSymbol>().getAssignment().visit(walk); break;
    case SymbolKind::Net:
      if (const auto* init = driver.as<slang::ast::NetSymbol>().getInitializer()) {
        init->visit(walk);
        walk.write_whole(driver.as<slang::ast::NetSymbol>());
      }
      break;
    case SymbolKind::PrimitiveInstance: {
      const auto& gate = driver.as<slang::ast::PrimitiveInstanceSymbol>();
      const auto ports = gate.getPortConnections();
      const size_t outputs = slang_release::gate_outputs(gate).value_or(0);
      for (size_t i = outputs; i < ports.size(); ++i) {
        ports[i]->visit(walk);
      }
      for (size_t i = 0; i < outputs && i < ports.size(); ++i) {
        walk.target(slang_release::output_target(*ports[i]), false);
      }
      break;
    }
    case SymbolKind::Instance: {
      std::vector<const slang::ast::Expression*> outputs;
      for (const auto* conn : driver.as<slang::ast::InstanceSymbol>().getPortConnections()) {
        const auto* expr = conn->port.kind == SymbolKind::Port ? conn->getExpression() : nullptr;
        if (expr == nullptr) {
          continue;
        }
        if (port_is_output(conn->port.as<slang::ast::PortSymbol>())) {
          outputs.push_back(&slang_release::output_target(*expr));
        } else {
          expr->visit(walk);
        }
      }
      for (const auto* output : outputs) {
        walk.target(*output, false);
      }
      break;
    }
    case SymbolKind::Subroutine: {
      const auto& sub = driver.as<slang::ast::SubroutineSymbol>();
      walk.run(sub.getBody());
      result = walk.finish();
      // Its own variables are nobody's business.
      absl::erase_if(result, [&](const auto& entry) {
        for (const auto* scope = entry.first->getParentScope(); scope != nullptr; scope = scope->asSymbol().getParentScope()) {
          if (&scope->asSymbol() == &driver) {
            return true;
          }
        }
        return false;
      });
      return result;
    }
    default: break;
  }
  result = walk.finish();
  return result;
}

const Slang_context::Drive_bits& Slang_context::drive_bits(const slang::ast::Symbol& driver, const slang::ast::ValueSymbol& sym) {
  static const Drive_bits kNothing;
  const auto& all = drive_map(driver);
  const auto it = all.find(&sym);
  return it == all.end() ? kNothing : it->second;
}

Slang_context::Drive_map Slang_context::statement_bits(const slang::ast::Statement& stmt) {
  Bit_walk walk(*this);
  walk.run(stmt);
  return walk.finish();
}
