// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Verilog high impedance and shared nets (see slang_release.hpp): which symbols of a module can hold a released bit,
// which nets have several writers, and the ordinary logic both become.

#include "slang_release.hpp"

#include <algorithm>
#include <array>
#include <functional>
#include <limits>
#include <optional>
#include <tuple>

#include "absl/strings/str_cat.h"
#include "bus_name.hpp"
#include "slang_context.hpp"
#include "slang_diag.hpp"

// clang-format off
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/expressions/AssignmentExpressions.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/expressions/LiteralExpressions.h"
#include "slang/ast/expressions/OperatorExpressions.h"
#include "slang/ast/statements/MiscStatements.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/ast/types/NetType.h"
// clang-format on

using slang::ast::ExpressionKind;
using slang::ast::SymbolKind;
using slang::ast::ValueSymbol;
using slang_release::Bit_runs;
using slang_release::Carried;
using slang_release::Drive;
using slang_release::Hidden_out;
using slang_release::Info;
using slang_release::Issue;
using slang_release::Level;
using slang_release::Net_kind;
using slang_release::Others;
using slang_release::output_target;
using slang_release::Pair_port;
using slang_release::Piece;
using slang_release::Shared_net;
using slang_release::Strength;
using slang_release::Symbol_set;
using slang_release::Through;
using slang_release::Through_map;

const slang::ast::Expression& slang_release::output_target(const slang::ast::Expression& conn) {
  if (const auto* assign = conn.as_if<slang::ast::AssignmentExpression>()) {
    return assign->left();
  }
  return conn;
}

std::optional<size_t> slang_release::gate_outputs(const slang::ast::PrimitiveInstanceSymbol& gate) {
  const auto name = gate.primitiveType.name;
  const auto ports = gate.getPortConnections().size();
  if (gate.primitiveType.primitiveKind == slang::ast::PrimitiveSymbol::UserDefined || ports == 0) {
    return std::nullopt;
  }
  if (name == "buf" || name == "not") {
    return ports - 1;
  }
  if (name == "pullup" || name == "pulldown") {
    return ports;
  }
  for (const std::string_view one : {"and", "nand", "or", "nor", "xor", "xnor", "bufif0", "bufif1", "notif0", "notif1"}) {
    if (name == one) {
      return 1;
    }
  }
  return std::nullopt;
}

namespace {

slang::SourceRange at(slang::SourceLocation loc) { return slang::SourceRange(loc, loc); }

Level level_of(slang::ast::DriveStrength s) {
  switch (s) {
    case slang::ast::DriveStrength::Supply: return Level::supply;
    case slang::ast::DriveStrength::Strong: return Level::strong;
    case slang::ast::DriveStrength::Pull  : return Level::pull;
    case slang::ast::DriveStrength::Weak  : return Level::weak;
    case slang::ast::DriveStrength::HighZ : return Level::highz;
  }
  return Level::strong;
}

Strength strength_of(const std::pair<std::optional<slang::ast::DriveStrength>, std::optional<slang::ast::DriveStrength>>& s) {
  Strength r;
  if (s.first) {
    r.zero = level_of(*s.first);
  }
  if (s.second) {
    r.one = level_of(*s.second);
  }
  return r;
}

// The strengths of a gate. A pull gate drives one value only, by default with pull strength.
Strength strength_of(const slang::ast::PrimitiveInstanceSymbol& gate) {
  const auto name = gate.primitiveType.name;
  const auto s = gate.getDriveStrength();
  if (name == "pullup") {
    return {.zero = Level::highz, .one = s.second ? level_of(*s.second) : Level::pull};
  }
  if (name == "pulldown") {
    return {.zero = s.first ? level_of(*s.first) : Level::pull, .one = Level::highz};
  }
  return strength_of(s);
}

bool is_pull_gate(std::string_view name) { return name == "pullup" || name == "pulldown"; }
bool is_tristate_gate(std::string_view name) { return name == "bufif0" || name == "bufif1" || name == "notif0" || name == "notif1"; }

const slang::ast::InstanceBodySymbol* enclosing_body(const slang::ast::Symbol& sym) {
  const auto* scope = sym.getParentScope();
  while (scope != nullptr) {
    const auto& s = scope->asSymbol();
    if (const auto* body = s.as_if<slang::ast::InstanceBodySymbol>()) {
      return body;
    }
    scope = s.getParentScope();
  }
  return nullptr;
}

// The body of a module that no other module instantiates.
bool is_top_body(const slang::ast::InstanceBodySymbol& body) {
  const auto* scope = body.parentInstance != nullptr ? body.parentInstance->getParentScope() : nullptr;
  return scope != nullptr && scope->asSymbol().kind == SymbolKind::Root;
}

// Whether a widening conversion copies the sign bit. An operand of an unsigned expression is extended with zeros even when
// it is signed (IEEE 1800 11.8.2); an assignment widens by the sign of its right side before slang changes the sign.
bool extends_sign(const slang::ast::ConversionExpression& conv) { return conv.operand().type->isSigned() && conv.type->isSigned(); }

bool is_interface_net(const ValueSymbol& sym) {
  const auto* body = enclosing_body(sym);
  return body != nullptr && body->parentInstance != nullptr && body->parentInstance->isInterface();
}

bool has_z(const slang::SVInt& v, int64_t lo, int64_t width) {
  if (!v.hasUnknown() || width <= 0) {
    return false;
  }
  const auto bits = static_cast<int64_t>(v.getBitWidth());
  for (int64_t i = std::max<int64_t>(lo, 0); i < std::min(lo + width, bits); ++i) {
    if (v[static_cast<int32_t>(i)].value == slang::logic_t::Z_VALUE) {
      return true;
    }
  }
  return false;
}

// Calls fn(part, lsb of the part) for each target of a possibly nested concatenation. False for any other shape that
// has several targets.
bool for_each_target(const slang::ast::Expression& lhs, int64_t lo, const std::function<int(const slang::ast::Type&)>& bits_of,
                     const std::function<void(const slang::ast::Expression&, int64_t)>& fn) {
  std::span<const slang::ast::Expression* const> parts;
  switch (lhs.kind) {
    case ExpressionKind::Concatenation          : parts = lhs.as<slang::ast::ConcatenationExpression>().operands(); break;
    case ExpressionKind::SimpleAssignmentPattern: parts = lhs.as<slang::ast::SimpleAssignmentPatternExpression>().elements(); break;
    case ExpressionKind::Conversion             : return for_each_target(lhs.as<slang::ast::ConversionExpression>().operand(), lo, bits_of, fn);
    case ExpressionKind::Streaming              : return false;
    default                                     : fn(lhs, lo); return true;
  }
  for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
    if (!for_each_target(**it, lo, bits_of, fn)) {
      return false;
    }
    lo += bits_of(*(*it)->type);
  }
  return true;
}

// The condition without its negations, and whether an odd number was removed.
std::pair<const slang::ast::Expression*, bool> plain_condition(const slang::ast::Expression* e) {
  bool negated = false;
  for (;;) {
    if (const auto* conv = e->as_if<slang::ast::ConversionExpression>(); conv != nullptr && conv->type->getBitWidth() == conv->operand().type->getBitWidth()) {
      e = &conv->operand();
      continue;
    }
    if (const auto* un = e->as_if<slang::ast::UnaryExpression>();
        un != nullptr
        && (un->op == slang::ast::UnaryOperator::LogicalNot || (un->op == slang::ast::UnaryOperator::BitwiseNot && un->operand().type->getBitWidth() == 1))) {
      negated = !negated;
      e = &un->operand();
      continue;
    }
    return {e, negated};
  }
}

struct Enable {
  const slang::ast::Expression* cond;
  bool active_low;
};

bool opposite(const Enable& a, const Enable& b) {
  const auto [ea, na] = plain_condition(a.cond);
  const auto [eb, nb] = plain_condition(b.cond);
  return (na != a.active_low) != (nb != b.active_low) && ea->isEquivalentTo(*eb);
}

// Enables `sel == 0`, `sel == 1`, ... for every value of a few bits: exactly one holds.
struct Decoded {
  const slang::ast::Expression* sel = nullptr;
  int bits = 0;
  std::vector<size_t> enables;  // by the value of sel
};
template <class Const_int>
std::optional<Decoded> decoded(const std::vector<Enable>& enables, const Const_int& const_int) {
  constexpr int max_bits = 10;
  Decoded result;
  for (size_t i = 0; i < enables.size(); ++i) {
    const auto [cond, negated] = plain_condition(enables[i].cond);
    const auto* test = cond->as_if<slang::ast::BinaryExpression>();
    if (test == nullptr || test->op != slang::ast::BinaryOperator::Equality || negated != enables[i].active_low) {
      return std::nullopt;
    }
    std::optional<int64_t> value = const_int(test->right());
    const slang::ast::Expression* sel = value ? &test->left() : &test->right();
    if (!value) {
      value = const_int(test->left());
    }
    while (sel->kind == ExpressionKind::Conversion) {
      const auto& op = sel->as<slang::ast::ConversionExpression>().operand();
      if (!op.type->isIntegral() || op.type->isSigned() || op.type->getBitWidth() > sel->type->getBitWidth()) {
        return std::nullopt;
      }
      sel = &op;
    }
    if (i == 0) {
      result = {sel, static_cast<int>(sel->type->getBitWidth()), {}};
      if (result.bits > max_bits || enables.size() != size_t{1} << result.bits || lhs_base_symbol(*sel) == nullptr) {
        return std::nullopt;
      }
      result.enables.assign(enables.size(), enables.size());
    }
    if (!value || *value < 0 || static_cast<size_t>(*value) >= enables.size() || !sel->isEquivalentTo(*result.sel)
        || std::exchange(result.enables[static_cast<size_t>(*value)], i) != enables.size()) {
      return std::nullopt;
    }
  }
  return result;
}

}  // namespace

bool slang_release::Bit_runs::add(int64_t lo, int64_t end) {
  if (lo >= end) {
    return false;
  }
  auto first = std::lower_bound(runs_.begin(), runs_.end(), lo, [](const Run& r, int64_t bit) { return r.second < bit; });
  if (first != runs_.end() && first->first <= lo && end <= first->second) {
    return false;
  }
  auto last = first;
  for (; last != runs_.end() && last->first <= end; ++last) {
    lo = std::min(lo, last->first);
    end = std::max(end, last->second);
  }
  first = runs_.erase(first, last);
  runs_.insert(first, {lo, end});
  return true;
}

std::vector<slang_release::Bit_runs::Run> slang_release::Bit_runs::within(int64_t lo, int64_t end) const {
  std::vector<Run> list;
  for (const auto& r : runs_) {
    if (std::max(lo, r.first) < std::min(end, r.second)) {
      list.emplace_back(std::max(lo, r.first), std::min(end, r.second));
    }
  }
  return list;
}

// ── analysis ────────────────────────────────────────────────────────────────

struct Slang_context::Release_scan {
  // Where a slice of an expression lands in the value that holds it: at `at`, or anywhere in `span` bits from there.
  struct Place {
    int64_t at;
    int64_t span;  // -1: in place
    Place sub(int64_t offset) const { return span < 0 ? Place{at + offset, -1} : *this; }
    Place anywhere(int64_t width) const { return span < 0 ? Place{at, width} : *this; }
  };
  // The bits [from, from + width) of `sym` that reach a value. No symbol: released bits.
  struct Moved {
    const ValueSymbol* sym;
    int64_t from;
    int64_t width;
    Place to;
    bool lost;  // through a form the lowering does not follow
  };
  // The symbols whose bits reach an expression unchanged.
  struct Moves {
    std::vector<const ValueSymbol*> syms;
    std::vector<const ValueSymbol*> lost;  // ... through a form the lowering does not follow
    bool z = false;                        // a z digit does
    bool lost_z = false;                   // ... through such a form
    std::vector<Moved>* bits = nullptr;    // the same per bit, when asked for
  };
  struct Child_port {
    const slang::ast::InstanceBodySymbol* body = nullptr;
    std::string_view name;
    bool closed = false;  // each inout of the instance is a pin of the top, which counts as driven
  };
  struct Range {
    const ValueSymbol* sym = nullptr;
    int64_t lo = 0, width = 0;
    bool exact = true;
  };
  struct Flow {
    const ValueSymbol* dst;
    const slang::ast::Expression* src;  // nullptr: a released bit from a child or a gate
    int64_t lo;                         // of the bits of src, or of the child's port
    int64_t width;
    bool lost = false;                  // through a child or a form the lowering does not follow
    std::optional<Range> to = {};       // the bits of dst; none: all of them
    std::optional<Child_port> child{};  // the child's port behind this flow
    bool clocked = false;               // a register stores the bits
  };
  struct Writer {
    const ValueSymbol* net;
    int64_t lo;
    int64_t width;
    bool exact;  // lo and width are known
    const slang::ast::Expression* rhs = nullptr;
    int64_t rhs_lo = 0;
    size_t flow = SIZE_MAX;  // the flow of rhs into the net
    Strength strength;
    bool releases = false;  // whatever rhs is: a gate or a child that releases
    bool unknown = false;   // an instance that leaves some bits undriven
    bool stub = false;      // a cell without a body: it may release
    bool pad = false;       // an inout read as an output, which may release it
    bool external = false;  // the outside of an inout port of this module
    bool pair = false;      // the inout port of an instance (compile.slang.inout_pair)
    bool pull = false;      // a pull gate
    bool pull_up = false;   // ... to 1
    bool inside = false;    // ... inside an instance, on its input
    bool echo = false;      // an output that releases, and that its module reads
    bool soft = false;      // an output with a pull, a weak writer or a wired net type
    bool maybe = false;     // a black box connection, which may be an input
    bool clocked = false;   // a nonblocking assignment of an edge-triggered process
    Child_port port;        // of the instance that writes
    slang::SourceRange where;
  };
  // The connections of one instance, by port name.
  struct Child_input {
    std::string_view port;
    const slang::ast::Expression* actual;
    bool tested;  // has a companion
  };
  struct Child {
    const slang::ast::InstanceBodySymbol* body;
    std::vector<Child_input> inputs{};
    std::vector<std::pair<std::string_view, const slang::ast::Expression*>> outputs{};
  };

  Slang_context& ctx;
  const slang::ast::InstanceBodySymbol& body;
  slang::ast::EvalContext eval;
  Info out;

  std::vector<Flow> flows;
  std::vector<Writer> writers;
  std::vector<const slang::ast::NetSymbol*> nets;
  std::vector<const ValueSymbol*> outputs, inputs;
  absl::flat_hash_map<const ValueSymbol*, std::string> port_names;
  std::vector<std::pair<const slang::ast::Expression*, const slang::ast::Expression*>> equalities;
  std::vector<const slang::ast::CaseStatement*> cases;
  std::vector<const slang::ast::Expression*> two_state;                      // operands of a conversion to two states
  std::vector<const slang::ast::Expression*> tested_actuals;                 // of a child's tested input
  std::vector<const slang::ast::Expression*> pulled_actuals;                 // of a child's input with a pull
  absl::flat_hash_map<const ValueSymbol*, Net_kind> wired_inputs;            // nets on a child's wand or wor input
  absl::flat_hash_set<const slang::ast::AssignmentExpression*> overwritten;  // see Collector::blocking_write
  // What the processes of the module assign, per process.
  struct Access {  // by a process, or by a continuous assignment or an instance when there is none
    const ValueSymbol* sym;
    const slang::ast::ProceduralBlockSymbol* process;
    Range range;
    slang::SourceRange where;
  };
  std::vector<Access> process_writes;
  std::vector<Access> accesses;                                // reads of a symbol or a part of it
  const slang::ast::ProceduralBlockSymbol* process = nullptr;  // being visited
  std::vector<Child> children;
  std::vector<std::tuple<Child_port, int64_t, slang::SourceRange>> unconnected;  // inputs of children with a wildcard, and their bits
  Symbol_set written;
  Symbol_set registers;
  Symbol_set memories;  // a memory stores a released bit as unknown, and drives what it reads
  absl::flat_hash_set<const slang::ast::SubroutineSymbol*> functions;
  bool any_z = false;
  absl::flat_hash_set<std::string> names;                                        // of the ports and their companions
  absl::flat_hash_set<const slang::ast::InstanceBodySymbol*> shared_interfaces;  // that another module accesses too

  Release_scan(Slang_context& c, const slang::ast::InstanceBodySymbol& b) : ctx(c), body(b), eval(b.asSymbol(), slang::ast::EvalFlags::CacheResults) {}

  static int64_t bits_of(const slang::ast::Type& t) { return tinfo(t).bits; }

  std::optional<int64_t> const_int(const slang::ast::Expression& e) {
    auto cv = e.eval(eval);
    if (cv.bad() || !cv.isInteger() || cv.integer().hasUnknown()) {
      return std::nullopt;
    }
    return cv.integer().as<int64_t>();
  }
  std::optional<slang::SVInt> const_value(const slang::ast::Expression& e) {
    auto cv = e.eval(eval);
    if (cv.bad() || !cv.isInteger()) {
      return std::nullopt;
    }
    return cv.integer();
  }

  // The bits of `value` that a select takes, relative to `value`. Without a value the position is only known at run
  // time.
  template <class Const_int>
  static std::optional<int64_t> select_offset(const slang::ast::Expression& sel, const Const_int& const_int) {
    const bool element = sel.kind == ExpressionKind::ElementSelect;
    const auto& value = element ? sel.as<slang::ast::ElementSelectExpression>().value() : sel.as<slang::ast::RangeSelectExpression>().value();
    if (!value.type->hasFixedRange()) {
      return std::nullopt;
    }
    const auto range = value.type->getFixedRange();
    const auto& ct = value.type->getCanonicalType();
    const int64_t elem = ct.isArray() ? bits_of(*ct.getArrayElementType()) : 1;
    auto lsb = [&](int64_t idx) { return static_cast<int64_t>(range.translateIndex(static_cast<int32_t>(idx))) * elem; };
    if (element) {
      const auto i = const_int(sel.as<slang::ast::ElementSelectExpression>().selector());
      return i ? std::optional(lsb(*i)) : std::nullopt;
    }
    const auto& rs = sel.as<slang::ast::RangeSelectExpression>();
    const auto l = const_int(rs.left());
    const auto r = const_int(rs.right());
    if (!l || !r) {
      return std::nullopt;
    }
    switch (rs.getSelectionKind()) {
      case slang::ast::RangeSelectionKind::Simple     : return std::min(lsb(*l), lsb(*r));
      case slang::ast::RangeSelectionKind::IndexedUp  : return std::min(lsb(*l), lsb(*l + *r - 1));
      case slang::ast::RangeSelectionKind::IndexedDown: return std::min(lsb(*l), lsb(*l - *r + 1));
    }
    return std::nullopt;
  }

  // The part of a symbol an assignment target covers.
  template <class Const_int>
  static Range range_of(const slang::ast::Expression& e, const Const_int& const_int) {
    switch (e.kind) {
      case ExpressionKind::NamedValue       :
      case ExpressionKind::HierarchicalValue: {
        const auto& sym = interface_signal(e.as<slang::ast::ValueExpressionBase>().symbol);
        return {&sym, 0, bits_of(sym.getType()), true};
      }
      case ExpressionKind::Conversion  : return range_of(e.as<slang::ast::ConversionExpression>().operand(), const_int);
      case ExpressionKind::MemberAccess: {
        const auto& ma = e.as<slang::ast::MemberAccessExpression>();
        auto r = range_of(ma.value(), const_int);
        if (const auto* field = ma.member.as_if<slang::ast::FieldSymbol>(); r.exact && field != nullptr && bit_layout_type(*ma.value().type)) {
          r.lo += field_bit_offset(*ma.value().type, *field);
          r.width = bits_of(*e.type);
        } else {
          r.exact = false;
        }
        return r;
      }
      case ExpressionKind::ElementSelect:
      case ExpressionKind::RangeSelect  : {
        const auto& value
            = e.kind == ExpressionKind::ElementSelect ? e.as<slang::ast::ElementSelectExpression>().value() : e.as<slang::ast::RangeSelectExpression>().value();
        auto r = range_of(value, const_int);
        const auto off = r.exact ? select_offset(e, const_int) : std::nullopt;
        if (off) {
          r.lo += *off;
          r.width = bits_of(*e.type);
        } else {
          r.exact = false;
        }
        return r;
      }
      default: return {nullptr, 0, 0, false};
    }
  }

  // The enable of `cond ? value : 'z`, or with the arms swapped.
  std::optional<Enable> enable_of(const slang::ast::Expression& e) {
    const auto* p = &e;
    while (p->kind == ExpressionKind::Conversion && p->type->isFourState()) {
      p = &p->as<slang::ast::ConversionExpression>().operand();
    }
    const auto* c = p->as_if<slang::ast::ConditionalExpression>();
    if (c == nullptr || c->conditions.size() != 1 || c->conditions[0].pattern != nullptr) {
      return std::nullopt;
    }
    const auto released = [&](const slang::ast::Expression& arm) {
      const auto v = const_value(arm);
      return v && v->countZs() == v->getBitWidth();
    };
    if (released(c->right()) == released(c->left()) || moves(released(c->right()) ? c->left() : c->right()).z) {
      return std::nullopt;
    }
    return Enable{c->conditions[0].expr, released(c->left())};
  }

  auto fold() {
    return [this](const slang::ast::Expression& e) { return const_int(e); };
  }
  std::optional<int64_t> select_offset(const slang::ast::Expression& sel) { return select_offset(sel, fold()); }
  Range range_of(const slang::ast::Expression& e) { return range_of(e, fold()); }

  // A constant: its z digits.
  static void digits(const slang::SVInt& value, int64_t lo, int64_t width, Moves& m, Place to) {
    if (!has_z(value, lo, width)) {
      return;
    }
    m.z = true;
    for (int64_t i = 0; m.bits != nullptr && i < width; ++i) {
      if (has_z(value, lo + i, 1)) {
        m.bits->push_back({nullptr, 0, 1, to.sub(i), false});
      }
    }
  }
  static void symbol(const ValueSymbol& sym, int64_t lo, int64_t width, Moves& m, Place to) {
    m.syms.push_back(&sym);
    if (m.bits != nullptr) {
      m.bits->push_back({&sym, lo, width, to, false});
    }
  }
  static void lost_digit(int64_t width, Moves& m, Place to) {
    m.z = m.lost_z = true;
    if (m.bits != nullptr) {
      m.bits->push_back({nullptr, 0, 1, to.anywhere(width), true});
    }
  }

  // Lists what the bits [lo, lo + width) of `e` come from. They land at `to`.
  void moves(const slang::ast::Expression& e, int64_t lo, int64_t width, Moves& m, Place to = {0, -1}) {
    if (width <= 0) {
      return;
    }
    switch (e.kind) {
      case ExpressionKind::IntegerLiteral              : digits(e.as<slang::ast::IntegerLiteral>().getValue(), lo, width, m, to); return;
      case ExpressionKind::UnbasedUnsizedIntegerLiteral: digits(e.as<slang::ast::UnbasedUnsizedIntegerLiteral>().getValue(), lo, width, m, to); return;
      case ExpressionKind::NamedValue                  :
      case ExpressionKind::HierarchicalValue           : {
        const auto& sym = interface_signal(e.as<slang::ast::ValueExpressionBase>().symbol);
        if (const auto value = constant_symbol(sym)) {
          digits(*value, lo, width, m, to);
          return;
        }
        if (is_constant_symbol(sym)) {
          if (constant_has_z(sym)) {  // an array: only a select of one element is followed
            lost_digit(width, m, to);
          }
          return;
        }
        if (const auto* owner = enclosing_body(sym); owner != nullptr && owner != &body && !is_interface_net(sym)) {
          if (ctx.release_info(*owner).releases.contains(&sym)) {
            lost_digit(width, m, to);  // a hierarchical reference does not carry the drive
            m.lost.push_back(&sym);
          }
          return;
        }
        symbol(sym, lo, width, m, to);
        return;
      }
      case ExpressionKind::Conversion: {
        const auto& conv = e.as<slang::ast::ConversionExpression>();
        if (!conv.type->isFourState()) {
          return;  // a released bit becomes 0
        }
        const auto& op = conv.operand();
        if (op.kind == ExpressionKind::IntegerLiteral || op.kind == ExpressionKind::UnbasedUnsizedIntegerLiteral) {
          if (const auto value = const_value(e)) {
            digits(*value, lo, width, m, to);
          }
          return;
        }
        const auto ti = tinfo(*op.type);
        if (lo < ti.bits) {
          moves(op, lo, std::min(width, ti.bits - lo), m, to);
        }
        if (extends_sign(conv) && lo + width > ti.bits && ti.bits > 0) {
          moves(op, ti.bits - 1, 1, m, to.anywhere(width));
        }
        return;
      }
      case ExpressionKind::Concatenation: parts(e.as<slang::ast::ConcatenationExpression>().operands(), lo, width, m, to); return;
      case ExpressionKind::Replication  : {
        const auto& op = e.as<slang::ast::ReplicationExpression>().concat();
        const auto bits = bits_of(*op.type);
        if (bits > 0 && lo / bits == (lo + width - 1) / bits) {
          moves(op, lo % bits, width, m, to);
        } else {
          moves(op, 0, bits, m, to.anywhere(width));
        }
        return;
      }
      case ExpressionKind::SimpleAssignmentPattern    :
      case ExpressionKind::StructuredAssignmentPattern:
      case ExpressionKind::ReplicatedAssignmentPattern:
        parts(static_cast<const slang::ast::AssignmentPatternExpressionBase&>(e).elements(), lo, width, m, to);
        return;
      case ExpressionKind::MemberAccess: {
        const auto& ma = e.as<slang::ast::MemberAccessExpression>();
        const auto* field = ma.member.as_if<slang::ast::FieldSymbol>();
        if (field == nullptr || !bit_layout_type(*ma.value().type) || constant_select(e, lo, width, m, to)) {
          return;
        }
        moves(ma.value(), field_bit_offset(*ma.value().type, *field) + lo, width, m, to);
        return;
      }
      case ExpressionKind::ElementSelect:
      case ExpressionKind::RangeSelect  : {
        const auto& value
            = e.kind == ExpressionKind::ElementSelect ? e.as<slang::ast::ElementSelectExpression>().value() : e.as<slang::ast::RangeSelectExpression>().value();
        if (constant_select(e, lo, width, m, to)) {
          return;
        }
        if (const auto off = select_offset(e)) {
          moves(value, *off + lo, width, m, to);
        } else {
          moves(value, 0, bits_of(*value.type), m, to.anywhere(width));
        }
        return;
      }
      case ExpressionKind::ConditionalOp: {
        const auto& c = e.as<slang::ast::ConditionalExpression>();
        if (c.conditions.size() == 1 && c.conditions[0].pattern == nullptr) {
          if (const auto taken = const_value(*c.conditions[0].expr); taken && !taken->hasUnknown()) {
            moves(static_cast<bool>(taken->reductionOr()) ? c.left() : c.right(), lo, width, m, to);
            return;
          }
        }
        moves(c.left(), lo, width, m, to);
        moves(c.right(), lo, width, m, to);
        return;
      }
      case ExpressionKind::Assignment: moves(e.as<slang::ast::AssignmentExpression>().right(), lo, width, m, to); return;
      case ExpressionKind::MinTypMax : moves(e.as<slang::ast::MinTypMaxExpression>().selected(), lo, width, m, to); return;
      case ExpressionKind::Call      : {
        const auto& call = e.as<slang::ast::CallExpression>();
        if (call.isSystemCall()) {
          const auto name = call.getSubroutineName();
          if ((name == "$signed" || name == "$unsigned") && call.arguments().size() == 1) {
            moves(*call.arguments()[0], lo, width, m, to);
          }
        } else if (const auto* ret = std::get<0>(call.subroutine)->returnValVar) {
          symbol(*ret, lo, width, m, to);
        }
        return;
      }
      case ExpressionKind::Streaming: {
        Moves inner;
        const size_t first = m.bits != nullptr ? m.bits->size() : 0;
        inner.bits = m.bits;
        for (const auto& s : e.as<slang::ast::StreamingConcatenationExpression>().streams()) {
          moves(*s.operand, 0, bits_of(*s.operand->type), inner, to.anywhere(width));
        }
        m.lost.insert(m.lost.end(), inner.syms.begin(), inner.syms.end());
        m.lost.insert(m.lost.end(), inner.lost.begin(), inner.lost.end());
        if (inner.z) {
          m.z = m.lost_z = true;
        }
        for (size_t k = first; m.bits != nullptr && k < m.bits->size(); ++k) {
          (*m.bits)[k].lost = true;
        }
        return;
      }
      default: return;  // every other operator drives its whole result
    }
  }

  void parts(std::span<const slang::ast::Expression* const> ops, int64_t lo, int64_t width, Moves& m, Place to) {
    int64_t at_bit = 0;
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
      const auto bits = bits_of(*(*it)->type);
      const auto begin = std::max(lo, at_bit);
      const auto end = std::min(lo + width, at_bit + bits);
      moves(**it, begin - at_bit, end - begin, m, to.sub(begin - lo));
      at_bit += bits;
    }
  }

  Moves moves(const slang::ast::Expression& e) {
    Moves m;
    moves(e, 0, bits_of(*e.type), m);
    return m;
  }

  static bool is_constant_symbol(const ValueSymbol& sym) {
    return sym.kind == SymbolKind::Parameter || sym.kind == SymbolKind::EnumValue || is_scope_const_variable(sym);
  }

  // A select with a constant position of a constant, such as an element of an unpacked array parameter.
  bool constant_select(const slang::ast::Expression& e, int64_t lo, int64_t width, Moves& m, Place to) {
    const auto* base = lhs_base_symbol(e);
    if (base == nullptr || !is_constant_symbol(*base)) {
      return false;
    }
    const auto value = const_value(e);
    if (value) {
      digits(*value, lo, width, m, to);
    }
    return value.has_value();
  }

  // A z digit anywhere in a constant.
  static bool any_digit_z(const slang::ConstantValue& cv) {
    if (cv.isInteger()) {
      return has_z(cv.integer(), 0, cv.integer().getBitWidth());
    }
    return cv.isUnpacked() && std::any_of(cv.elements().begin(), cv.elements().end(), [](const auto& e) { return any_digit_z(e); });
  }
  bool constant_has_z(const ValueSymbol& sym) {
    if (const auto* param = sym.as_if<slang::ast::ParameterSymbol>()) {
      return any_digit_z(param->getValue());
    }
    const auto v = constant_symbol(sym);
    return v && has_z(*v, 0, v->getBitWidth());
  }

  // The value of a parameter, an enum member or a `const` variable.
  std::optional<slang::SVInt> constant_symbol(const ValueSymbol& sym) {
    if (const auto* param = sym.as_if<slang::ast::ParameterSymbol>()) {
      const auto& cv = param->getValue();
      return cv.isInteger() ? std::optional(cv.integer()) : std::nullopt;
    }
    if (const auto* member = sym.as_if<slang::ast::EnumValueSymbol>()) {
      const auto& cv = member->getValue();
      return cv.isInteger() ? std::optional(cv.integer()) : std::nullopt;
    }
    if (is_scope_const_variable(sym)) {
      return ctx.const_variable_value(sym);
    }
    return std::nullopt;
  }

  // `assign n = n`: this writer adds nothing to the other writers of n.
  template <class Const_int>
  static bool is_self_copy(const slang::ast::Expression& lhs, const slang::ast::Expression& rhs, const Const_int& const_int) {
    if (lhs.type->getBitWidth() != rhs.type->getBitWidth() || lhs_base_symbol(rhs) == nullptr || lhs_base_symbol(lhs) != lhs_base_symbol(rhs)) {
      return false;
    }
    const auto l = range_of(lhs, const_int), r = range_of(rhs, const_int);
    return l.exact && r.exact && l.lo == r.lo && l.width == r.width;
  }

  // ── collection ──
  void note_target(const slang::ast::Expression& lhs, const Writer& proto, bool structural) {
    const bool followed = for_each_target(
        lhs, proto.rhs_lo, [](const slang::ast::Type& t) { return tinfo(t).bits; },
        [&](const slang::ast::Expression& part, int64_t lo) {
          const auto r = range_of(part);
          if (r.sym == nullptr) {
            return;
          }
          written.insert(r.sym);
          const auto width = bits_of(*part.type);
          size_t flow = SIZE_MAX;
          if (proto.rhs != nullptr) {
            flow = flows.size();
            flows.push_back({.dst = r.sym, .src = proto.rhs, .lo = lo, .width = width, .to = r, .clocked = proto.clocked});
          }
          if ((proto.releases || proto.strength.releases()) && part.type->isFourState()) {
            flows.push_back({r.sym, nullptr, lo, width, false, r, proto.port});
          }
          if (r.sym->kind == SymbolKind::Variable && enclosing_body(*r.sym) == &body) {
            process_writes.push_back({r.sym, process, r, part.sourceRange});
          }
          if (structural && (r.sym->kind == SymbolKind::Net || is_interface_net(*r.sym))) {
            auto w = proto;
            w.net = r.sym;
            w.lo = r.lo;
            w.width = r.width;
            w.exact = r.exact;
            w.rhs_lo = lo;
            w.flow = flow;
            writers.push_back(w);
          }
        });
    if (!followed && proto.rhs != nullptr) {
      // `{<<{a, b}} = rhs`: the targets are written, the drive does not follow.
      struct Targets : slang::ast::ASTVisitor<Targets, slang::ast::VisitFlags::AllGood> {
        std::vector<const ValueSymbol*> syms;
        void handle(const slang::ast::ValueExpressionBase& v) { syms.push_back(&interface_signal(v.symbol)); }
      } targets;
      lhs.visit(targets);
      for (const auto* sym : targets.syms) {
        flows.push_back({sym, proto.rhs, 0, bits_of(*proto.rhs->type), true});
      }
    }
  }

  struct Collector : slang::ast::ASTVisitor<Collector, slang::ast::VisitFlags::AllGood> {
    Release_scan& scan;
    const ValueSymbol* ret = nullptr;  // of the function being visited
    bool target = false;               // inside the left side of an assignment
    explicit Collector(Release_scan& s) : scan(s) {}

    void literal(const slang::SVInt& v) { scan.any_z = scan.any_z || (v.hasUnknown() && v.countZs() != 0); }
    void handle(const slang::ast::IntegerLiteral& e) { literal(e.getValue()); }
    void handle(const slang::ast::UnbasedUnsizedIntegerLiteral& e) { literal(e.getValue()); }
    void handle(const slang::ast::ValueExpressionBase& e) {
      if (is_constant_symbol(e.symbol)) {
        scan.any_z = scan.any_z || scan.constant_has_z(e.symbol);
      } else {
        read(e);
      }
    }
    // `e` is a symbol or a select of one.
    void read(const slang::ast::Expression& e) {
      if (!target) {
        if (const auto r = scan.range_of(e); r.sym != nullptr) {
          scan.accesses.push_back({r.sym, scan.process, r, e.sourceRange});
        }
      }
    }
    template <class Select>
    void select(const Select& e) {
      if (lhs_base_symbol(e) == nullptr || is_constant_symbol(*lhs_base_symbol(e))) {
        visitDefault(e);
        return;
      }
      read(e);
      const bool saved = std::exchange(target, true);  // the symbol was noted, its selectors were not
      e.value().visit(*this);
      target = saved;
    }
    void selector(const slang::ast::Expression& e) {
      const bool saved = std::exchange(target, false);
      e.visit(*this);
      target = saved;
    }
    void handle(const slang::ast::MemberAccessExpression& e) { select(e); }
    void handle(const slang::ast::ElementSelectExpression& e) {
      select(e);
      if (lhs_base_symbol(e) != nullptr && !is_constant_symbol(*lhs_base_symbol(e))) {
        selector(e.selector());
      }
    }
    void handle(const slang::ast::RangeSelectExpression& e) {
      select(e);
      if (lhs_base_symbol(e) != nullptr && !is_constant_symbol(*lhs_base_symbol(e))) {
        selector(e.left());
        selector(e.right());
      }
    }
    // `v = a; v = ~v;`, the form of a complement in printed Verilog: the first write only feeds an operator, so v does not
    // take the drive of `a`.
    static const slang::ast::Expression* operand_of_not(const slang::ast::Expression& e) {
      const auto* p = &e;
      while (p->kind == ExpressionKind::Conversion) {
        p = &p->as<slang::ast::ConversionExpression>().operand();
      }
      const auto* un = p->as_if<slang::ast::UnaryExpression>();
      if (un == nullptr || un->op != slang::ast::UnaryOperator::BitwiseNot) {
        return nullptr;
      }
      p = &un->operand();
      while (p->kind == ExpressionKind::Conversion) {
        p = &p->as<slang::ast::ConversionExpression>().operand();
      }
      return p->kind == ExpressionKind::NamedValue ? p : nullptr;
    }
    static const slang::ast::AssignmentExpression* blocking_write(const slang::ast::Statement& s) {
      const auto* st = s.as_if<slang::ast::ExpressionStatement>();
      const auto* assign = st != nullptr ? st->expr.as_if<slang::ast::AssignmentExpression>() : nullptr;
      return assign != nullptr && !assign->isNonBlocking() && !assign->isCompound() && assign->left().kind == ExpressionKind::NamedValue ? assign : nullptr;
    }
    void handle(const slang::ast::StatementList& s) {
      for (size_t i = 0; i + 1 < s.list.size(); ++i) {
        const auto* first = blocking_write(*s.list[i]);
        const auto* second = first != nullptr ? blocking_write(*s.list[i + 1]) : nullptr;
        const auto* arg = second != nullptr ? operand_of_not(second->right()) : nullptr;
        if (arg == nullptr) {
          continue;
        }
        const auto& sym = first->left().as<slang::ast::ValueExpressionBase>().symbol;
        if (&sym == &second->left().as<slang::ast::ValueExpressionBase>().symbol && &sym == &arg->as<slang::ast::ValueExpressionBase>().symbol) {
          scan.overwritten.insert(first);
        }
      }
      visitDefault(s);
    }
    void handle(const slang::ast::AssignmentExpression& e) {
      if (e.right().kind != ExpressionKind::EmptyArgument) {
        Writer w;
        w.rhs = e.isCompound() || scan.overwritten.contains(&e) ? nullptr : &e.right();
        w.clocked = e.isNonBlocking() && scan.process != nullptr && edge_trigger_count(*scan.process) > 0;
        scan.note_target(e.left(), w, false);
      }
      const bool saved = std::exchange(target, true);
      e.left().visit(*this);
      target = saved;
      e.right().visit(*this);
    }
    void handle(const slang::ast::BinaryExpression& e) {
      if (e.op == slang::ast::BinaryOperator::CaseEquality || e.op == slang::ast::BinaryOperator::CaseInequality) {
        scan.equalities.emplace_back(&e.left(), &e.right());
      }
      visitDefault(e);
    }
    void handle(const slang::ast::ConversionExpression& e) {
      if (!e.type->isFourState() && e.operand().type->isFourState()) {
        scan.two_state.push_back(&e.operand());
      }
      visitDefault(e);
    }
    void handle(const slang::ast::CaseStatement& s) {
      scan.cases.push_back(&s);
      s.expr.visit(*this);
      for (const auto& item : s.items) {
        for (const auto* e : item.expressions) {
          // The digits of a constant item are a pattern.
          if (s.condition == slang::ast::CaseStatementCondition::Normal || !scan.const_value(*e)) {
            e->visit(*this);
          }
        }
        item.stmt->visit(*this);
      }
      if (s.defaultCase != nullptr) {
        s.defaultCase->visit(*this);
      }
    }
    void handle(const slang::ast::VariableDeclStatement& s) {
      if (const auto* init = s.symbol.getInitializer()) {
        scan.flows.push_back({&s.symbol, init, 0, bits_of(s.symbol.getType())});
        init->visit(*this);
      }
    }
    void handle(const slang::ast::ReturnStatement& s) {
      if (s.expr != nullptr) {
        if (ret != nullptr) {
          scan.flows.push_back({ret, s.expr, 0, bits_of(ret->getType())});
        }
        s.expr->visit(*this);
      }
    }
    void handle(const slang::ast::ImmediateAssertionStatement& s) {
      if (!scan.ctx.options_.ignore_assertions) {
        visitDefault(s);
      }
    }
    void handle(const slang::ast::ConcurrentAssertionStatement& s) {
      if (!scan.ctx.options_.ignore_assertions) {
        visitDefault(s);
      }
    }
    void handle(const slang::ast::CallExpression& e) {
      if (!e.isSystemCall()) {
        const auto* sub = std::get<0>(e.subroutine);
        const auto formals = sub->getArguments();
        const auto actuals = e.arguments();
        for (size_t i = 0; i < formals.size() && i < actuals.size(); ++i) {
          if (formals[i]->direction == slang::ast::ArgumentDirection::In) {
            scan.flows.push_back({formals[i], actuals[i], 0, bits_of(formals[i]->getType())});
          }
        }
        if (scan.functions.insert(sub).second) {
          Collector inner(scan);
          inner.ret = sub->returnValVar;
          sub->getBody().visit(inner);
        }
      }
      visitDefault(e);
    }
  };

  void visit(const slang::ast::Expression& e, bool target = false) {
    Collector c(*this);
    c.target = target;
    e.visit(c);
  }

  void walk(const slang::ast::Scope& scope) {
    for (const auto& member : scope.members()) {
      switch (member.kind) {
        case SymbolKind::Net: {
          const auto& net = member.as<slang::ast::NetSymbol>();
          nets.push_back(&net);
          if (const auto* init = net.getInitializer()) {
            visit(*init);
            written.insert(&net);
            Writer w{.net = &net, .lo = 0, .width = bits_of(net.getType()), .exact = true, .rhs = init, .where = init->sourceRange};
            w.strength = strength_of(net.getDriveStrength());
            any_z = any_z || w.strength.releases();
            w.flow = flows.size();
            flows.push_back({&net, init, 0, w.width});
            if (w.strength.releases()) {
              flows.push_back({&net, nullptr, 0, w.width});
            }
            writers.push_back(w);
          }
          break;
        }
        case SymbolKind::ContinuousAssign: {
          const auto& ca = member.as<slang::ast::ContinuousAssignSymbol>();
          if (const auto* assign = ca.getAssignment().as_if<slang::ast::AssignmentExpression>()) {
            visit(assign->left(), true);
            visit(assign->right());
            Writer w;
            w.rhs = &assign->right();
            w.where = assign->sourceRange;
            w.strength = strength_of(ca.getDriveStrength());
            any_z = any_z || w.strength.releases();
            note_target(assign->left(), w, !is_self_copy(assign->left(), assign->right(), fold()));
          }
          break;
        }
        case SymbolKind::ProceduralBlock: {
          const auto& block = member.as<slang::ast::ProceduralBlockSymbol>();
          if (block.procedureKind != slang::ast::ProceduralBlockKind::Initial && block.procedureKind != slang::ast::ProceduralBlockKind::Final) {
            Collector c(*this);
            process = &block;
            block.getBody().visit(c);
            process = nullptr;
          }
          break;
        }
        case SymbolKind::PrimitiveInstance: gate(member.as<slang::ast::PrimitiveInstanceSymbol>()); break;
        case SymbolKind::Instance         : instance(member.as<slang::ast::InstanceSymbol>()); break;
        case SymbolKind::InstanceArray    : walk(member.as<slang::ast::InstanceArraySymbol>()); break;
        case SymbolKind::UninstantiatedDef: black_box(member.as<slang::ast::UninstantiatedDefSymbol>()); break;
        case SymbolKind::GenerateBlock:
          if (!member.as<slang::ast::GenerateBlockSymbol>().isUninstantiated) {
            walk(member.as<slang::ast::GenerateBlockSymbol>());
          }
          break;
        case SymbolKind::GenerateBlockArray:
          for (const auto* entry : member.as<slang::ast::GenerateBlockArraySymbol>().entries) {
            if (!entry->isUninstantiated) {
              walk(*entry);
            }
          }
          break;
        default: break;
      }
    }
  }

  void gate(const slang::ast::PrimitiveInstanceSymbol& g) {
    const auto name = g.primitiveType.name;
    const auto ports = g.getPortConnections();
    const auto outs = slang_release::gate_outputs(g).value_or(1);
    Writer w;
    w.where = at(g.location);
    w.strength = strength_of(g);
    w.releases = is_tristate_gate(name);
    w.pull = is_pull_gate(name);
    w.pull_up = name == "pullup";
    any_z = any_z || w.releases || (!w.pull && w.strength.releases());
    if (is_pull_gate(name)) {
      w.strength.zero = w.strength.one = std::max(w.strength.zero, w.strength.one);  // it always drives its one value
    }
    for (size_t i = 0; i < ports.size(); ++i) {
      if (ports[i] == nullptr) {
        continue;
      }
      if (i < outs) {
        note_target(output_target(*ports[i]), w, true);
      } else {
        visit(*ports[i]);
      }
    }
  }

  void instance(const slang::ast::InstanceSymbol& inst) {
    if (!inst.isModule()) {
      return;  // an interface holds nets only
    }
    const auto* child = lowering_body(inst);
    const auto& info = ctx.release_info(*child);
    const bool stub = is_stub(*child);
    const auto release = !info.out_drive.empty() || !info.in_drive.empty();
    any_z = any_z || release;
    out.open_nets |= info.open_nets;
    out.wildcards |= info.wildcards;
    const bool closed = root() && !info.pairs.empty() && std::all_of(inst.getPortConnections().begin(), inst.getPortConnections().end(), [&](const auto* conn) {
                          const auto* port = conn->port.template as_if<slang::ast::PortSymbol>();
                          if (port == nullptr || !ctx.is_pair_port(*port)) {
                            return true;
                          }
                          const auto* pin = conn->getExpression() != nullptr ? range_of(output_target(*conn->getExpression())).sym : nullptr;
                          return pin != nullptr && is_pair(*pin);
                        });
    Child kid{.body = child};
    for (const auto* conn : inst.getPortConnections()) {
      if (conn->port.kind == SymbolKind::InterfacePort) {
        note_shared_interface(conn->getIfaceConn().first);
        interface_writers(*conn);
        continue;
      }
      const auto* expr = conn->getExpression();
      if (conn->port.kind != SymbolKind::Port) {
        continue;
      }
      const auto& port = conn->port.as<slang::ast::PortSymbol>();
      if (expr == nullptr) {
        if (info.wildcards && port.direction == slang::ast::ArgumentDirection::In && !info.in_drive.contains(port.name)) {
          unconnected.emplace_back(Child_port{child, port.name}, bits_of(port.getType()), at(inst.location));
        }
        continue;
      }
      if (ctx.is_pair_port(port) && ctx.reads_input_pin(info, port, output_target(*expr))) {
        visit(output_target(*expr));
        pulled_actuals.push_back(&output_target(*expr));
      } else if (ctx.is_pair_port(port)) {
        Writer w;
        w.where = expr->sourceRange;
        w.releases = true;
        w.pair = true;
        note_target(output_target(*expr), w, true);
      } else if (ctx.port_is_output(port)) {
        Writer w;
        w.where = expr->sourceRange;
        const auto open = info.undriven_out.find(port.name);
        w.releases = open != info.undriven_out.end() && open->second;
        if (info.out_drive.contains(port.name)) {
          w.releases |= !closed || !ctx.release_scan(*child).own_out(port.name, true).of(Kind::told).empty();
        }
        w.unknown = open != info.undriven_out.end() && !open->second;
        w.stub = stub;
        w.pad = info.open_pads.contains(port.name);
        w.soft = info.soft_out.contains(port.name);
        w.echo = info.echo_out.contains(port.name);
        w.port = {child, port.name, closed};
        note_target(output_target(*expr), w, true);
        kid.outputs.emplace_back(port.name, &output_target(*expr));
      } else if (port.direction == slang::ast::ArgumentDirection::In) {
        visit(*expr);
        const auto pull = info.in_pull.find(port.name);
        if (pull != info.in_pull.end()) {
          pulled_actuals.push_back(expr);
          note_child_pull(*expr, pull->second);
        }
        const bool tested = info.in_drive.contains(port.name);
        if (tested) {
          tested_actuals.push_back(expr);
        }
        if (tested || pull == info.in_pull.end() || pull->second.find('z') != std::string::npos) {
          kid.inputs.push_back({port.name, expr, tested});
        }
        if (const auto* inner = port.internalSymbol != nullptr ? port.internalSymbol->as_if<ValueSymbol>() : nullptr;
            inner != nullptr && is_wired(kind_of(*inner))) {
          if (const auto r = range_of(*expr); r.sym != nullptr) {
            wired_inputs.emplace(r.sym, kind_of(*inner));
          }
        }
      }
    }
    if (!kid.inputs.empty() || !info.hidden_out.empty() || info.open_nets) {
      children.push_back(std::move(kid));
    }
  }

  // Calls fn(net, first bit of the net, width, 0 or 1) for each run of bits of a net that the pull on a child's input writes.
  // Any other operand of the connection is a value, and the pull only reaches the port.
  template <class Const_int, class Fn>
  static void for_each_pull(const slang::ast::Expression& actual, std::string_view digits, const Const_int& const_int, const Fn& fn) {
    const auto bits = static_cast<int64_t>(digits.size());
    for_each_target(
        actual, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
        [&](const slang::ast::Expression& part, int64_t lo) {
          const auto r = range_of(part, const_int);
          if (r.sym == nullptr || r.sym->kind != SymbolKind::Net || !r.exact) {
            return;
          }
          const auto digit = [&](int64_t i) { return lo + i < bits ? digits[static_cast<size_t>(bits - 1 - lo - i)] : 'z'; };
          for (int64_t i = 0, next = 0; i < r.width; i = next) {
            for (next = i + 1; next < r.width && digit(next) == digit(i); ++next) {
            }
            for (const bool up : {false, true}) {
              if (digit(i) == 'x' || digit(i) == (up ? '1' : '0')) {
                fn(*r.sym, r.lo + i, next - i, up);
              }
            }
          }
        });
  }
  void note_child_pull(const slang::ast::Expression& actual, std::string_view digits) {
    for_each_pull(actual, digits, fold(), [&](const ValueSymbol& net, int64_t lo, int64_t width, bool up) {
      written.insert(&net);
      writers.push_back({
          .net = &net,
          .lo = lo,
          .width = width,
          .exact = true,
          .strength = {.zero = Level::pull, .one = Level::pull},
          .pull = true,
          .pull_up = up,
          .inside = true,
          .where = actual.sourceRange
      });
    });
  }

  // A module that only states an interface: whether it releases an output is not known.
  bool is_stub(const slang::ast::InstanceBodySymbol& child) const { return is_stub(ctx.sm_, child); }
  static bool is_stub(const slang::SourceManager* sm, const slang::ast::InstanceBodySymbol& child) {
    if (is_liberty_interface_definition(sm, child.getDefinition())) {
      return true;
    }
    for (const auto* attr : child.getCompilation().getAttributes(child.getDefinition())) {
      if (attr->name == "blackbox") {
        return true;
      }
    }
    return false;
  }

  void note_shared_interface(const slang::ast::Symbol* s) {
    if (s == nullptr) {
      return;
    }
    if (const auto* array = s->as_if<slang::ast::InstanceArraySymbol>()) {
      for (const auto* e : array->elements) {
        note_shared_interface(e);
      }
    } else if (const auto* inst = s->as_if<slang::ast::InstanceSymbol>()) {
      shared_interfaces.insert(&inst->body);
    }
  }
  void interface_writers(const slang::ast::PortConnection& conn) {
    const auto [connected, view] = conn.getIfaceConn();
    if (connected == nullptr || view == nullptr) {
      return;
    }
    const auto view_name = view->name;
    std::function<void(const slang::ast::Symbol&)> leaves = [&](const slang::ast::Symbol& s) {
      if (const auto* array = s.as_if<slang::ast::InstanceArraySymbol>()) {
        for (const auto* e : array->elements) {
          leaves(*e);
        }
        return;
      }
      const auto* inst = s.as_if<slang::ast::InstanceSymbol>();
      const auto* modport = inst != nullptr ? inst->body.find(view_name) : nullptr;
      if (modport == nullptr || modport->kind != SymbolKind::Modport) {
        return;
      }
      for (const auto& member : modport->as<slang::ast::ModportSymbol>().members()) {
        const auto* mp = member.as_if<slang::ast::ModportPortSymbol>();
        const auto* sig = mp != nullptr && mp->internalSymbol != nullptr ? mp->internalSymbol->as_if<ValueSymbol>() : nullptr;
        if (sig != nullptr && mp->direction == slang::ast::ArgumentDirection::Out) {
          written.insert(sig);
          Writer w{.net = sig, .lo = 0, .width = bits_of(sig->getType()), .exact = true};
          w.where = conn.getExpression() != nullptr ? conn.getExpression()->sourceRange : at(sig->location);
          writers.push_back(w);
        }
      }
    };
    leaves(*connected);
  }

  void black_box(const slang::ast::UninstantiatedDefSymbol& ud) {
    for (const auto* conn : ud.getPortConnections()) {
      const auto* expr = unknown_conn_expr(conn);
      if (expr == nullptr) {
        continue;
      }
      visit(*expr);
      Writer w;
      w.where = expr->sourceRange;
      w.maybe = true;
      for_each_target(
          *expr, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
          [&](const slang::ast::Expression& part, int64_t) {
            if (const auto r = range_of(part); r.sym != nullptr && r.sym->kind == SymbolKind::Net) {
              auto one = w;
              one.net = r.sym;
              one.lo = r.lo;
              one.width = r.width;
              one.exact = r.exact;
              written.insert(r.sym);
              writers.push_back(one);
            }
          });
    }
  }

  // ── decisions ──
  struct Net_use {
    const ValueSymbol* sym = nullptr;
    Shared_net net;
    std::vector<size_t> writers;              // that are known to write
    std::vector<size_t> boxes;                // black boxes
    std::vector<std::vector<size_t>> pieces;  // writers per piece
    bool overlap = false;                     // two writers on one bit
    bool uncovered = false;                   // a bit without a writer
    bool pulled() const { return net.kind == Net_kind::pull0 || net.kind == Net_kind::pull1; }
    bool supply() const { return net.kind == Net_kind::supply0 || net.kind == Net_kind::supply1; }
    // More than one writer, or a net type that is a writer itself, decides a bit.
    bool shared = false;
    bool inout = false;   // an inout of the module or of an instance
    bool inside = false;  // a pull inside an instance
    bool candidate() const { return overlap || pulled() || supply() || inout || inside; }
    bool input = false;  // the parent writes it too
  };

  static Net_kind kind_of(const ValueSymbol& sym) {
    const auto* net = sym.as_if<slang::ast::NetSymbol>();
    if (net == nullptr) {
      return Net_kind::wire;
    }
    switch (net->netType.netKind) {
      case slang::ast::NetType::WAnd   :
      case slang::ast::NetType::TriAnd : return Net_kind::wired_and;
      case slang::ast::NetType::WOr    :
      case slang::ast::NetType::TriOr  : return Net_kind::wired_or;
      case slang::ast::NetType::Tri0   : return Net_kind::pull0;
      case slang::ast::NetType::Tri1   : return Net_kind::pull1;
      case slang::ast::NetType::Supply0: return Net_kind::supply0;
      case slang::ast::NetType::Supply1: return Net_kind::supply1;
      default                          : return Net_kind::wire;
    }
  }

  static bool is_wired(Net_kind kind) { return kind == Net_kind::wired_and || kind == Net_kind::wired_or; }

  static bool crosses_port(const Strength& s) {
    const auto ok = [](Level l) { return l == Level::strong || l == Level::highz; };
    return ok(s.zero) && ok(s.one);
  }

  void issue(slang::SourceRange where, std::string_view code, std::string message, std::string_view hint = {}, bool warning = false) {
    out.issues.push_back({where, std::string(code), std::move(message), std::string(hint), warning});
  }
  static std::string quoted(const ValueSymbol& sym) { return absl::StrCat("'", sym.name, "'"); }

  void collect_ports() {
    for (const auto* p : body.getPortList()) {
      if (const auto* bus = p->as_if<slang::ast::InterfacePortSymbol>()) {
        note_shared_interface(bus->getConnection().first);
      }
      const auto* port = p->as_if<slang::ast::PortSymbol>();
      const auto* sym = port != nullptr && port->internalSymbol != nullptr ? port->internalSymbol->as_if<ValueSymbol>() : nullptr;
      if (sym == nullptr) {
        continue;
      }
      port_names.emplace(sym, std::string(port->name));
      switch (port->direction) {
        case slang::ast::ArgumentDirection::Out: outputs.push_back(sym); break;
        case slang::ast::ArgumentDirection::In : inputs.push_back(sym); break;
        default:
          if (ctx.is_pair_port(*port)) {
            outside(*port, *sym);
          } else {
            pads.insert(sym);
          }
      }
    }
  }

  // Another top can instantiate a top, and then both use this body.
  bool root() const { return is_top_body(body) && body.getDefinition().getInstanceCount() <= 1; }

  // An inout that is two ports (compile.slang.inout_pair).
  bool is_pair(const ValueSymbol& sym) const {
    const auto port = port_names.find(&sym);
    return port != port_names.end() && out.pairs.contains(port->second);
  }

  // An inout is a net that the outside writes too.
  void outside(const slang::ast::PortSymbol& port, const ValueSymbol& sym) {
    const bool root = this->root();
    if (kind_of(sym) != Net_kind::wire || !sym.getType().isIntegral()) {
      issue(at(port.location), "unsupported-inout-port",
            absl::StrCat("the inout port ", quoted(sym), " is not a plain wire: its net type or its data type does not cross the port"));
      return;
    }
    Writer w{.net = &sym, .lo = 0, .width = bits_of(sym.getType()), .exact = true, .flow = flows.size(), .where = at(port.location)};
    w.releases = !root;
    w.external = true;
    if (!root) {
      flows.push_back({&sym, nullptr, 0, w.width});
    } else {
      w.flow = SIZE_MAX;
    }
    writers.push_back(w);
    written.insert(&sym);
    any_z = true;
    out.pairs.emplace(std::string(port.name), Pair_port{.drive = companion_name(port.name),
                                                        .in = companion_name(port.name, "__in"),
                                                        .in_drive = root ? std::string{} : companion_name(port.name, "__in__drive")});
  }

  std::string companion_name(std::string_view port, std::string_view suffix = "__drive") {
    if (names.empty()) {
      for (const auto* p : body.getPortList()) {
        names.emplace(p->name);
      }
    }
    auto name = absl::StrCat(port, suffix);
    while (!names.insert(name).second) {
      name += '_';
    }
    return name;
  }

  // Splits a net where the set of its writers changes.
  void cut(Net_use& use) const {
    auto& cuts = use.net.cuts;
    cuts = {0, use.net.bits};
    for (const auto w : use.writers) {
      cuts.push_back(std::clamp<int64_t>(writers[w].lo, 0, use.net.bits));
      cuts.push_back(std::clamp<int64_t>(writers[w].lo + writers[w].width, 0, use.net.bits));
    }
    std::sort(cuts.begin(), cuts.end());
    cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());
    use.pieces.assign(cuts.size() - 1, {});
    for (const auto w : use.writers) {
      const auto first = std::lower_bound(cuts.begin(), cuts.end(), std::max<int64_t>(writers[w].lo, 0)) - cuts.begin();
      for (auto p = static_cast<size_t>(first); p + 1 < cuts.size() && cuts[p] < writers[w].lo + writers[w].width; ++p) {
        use.pieces[p].push_back(w);
      }
    }
    for (const auto& piece : use.pieces) {
      use.overlap |= piece.size() > 1;
      use.uncovered |= piece.empty();
    }
  }

  // The nets that need a closer look, in declaration order.
  std::vector<Net_use> net_uses() {
    absl::flat_hash_map<const ValueSymbol*, std::vector<size_t>> of;
    std::vector<const ValueSymbol*> order(nets.begin(), nets.end());
    for (size_t w = 0; w < writers.size(); ++w) {
      auto& list = of[writers[w].net];
      if (list.empty() && enclosing_body(*writers[w].net) != &body) {
        order.push_back(writers[w].net);
      }
      list.push_back(w);
    }
    std::vector<Net_use> uses;
    for (const auto* sym : order) {
      const auto it = of.find(sym);
      const auto kind = kind_of(*sym);
      if (it == of.end() && kind == Net_kind::wire) {
        continue;
      }
      Net_use use{.sym = sym};
      use.net.kind = kind;
      use.net.bits = static_cast<int>(bits_of(sym->getType()));
      if (it != of.end()) {
        for (const auto w : it->second) {
          (writers[w].maybe ? use.boxes : use.writers).push_back(w);
          use.inout |= writers[w].external || writers[w].pair;
          use.inside |= writers[w].inside;
        }
      }
      const auto port = port_names.find(sym);
      use.input = port != port_names.end() && std::find(inputs.begin(), inputs.end(), sym) != inputs.end();
      const bool whole = use.writers.size() != 1 || writers[use.writers.front()].width >= use.net.bits;
      if (!use.inout && !use.inside && use.writers.size() + use.boxes.size() < 2 && whole && kind == Net_kind::wire && (!use.input || use.writers.empty())) {
        const auto* net = sym->as_if<slang::ast::NetSymbol>();
        if (net == nullptr || (net->netType.netKind != slang::ast::NetType::TriReg && net->netType.netKind != slang::ast::NetType::UserDefined)) {
          continue;
        }
      }
      if (use.net.bits > 0) {
        cut(use);
        uses.push_back(std::move(use));
      }
    }
    return uses;
  }

  // The parent writes an input: what the module adds to that net is a pull, which the parent resolves with the other writers.
  void note_input(const Net_use& use) {
    const auto& sym = *use.sym;
    const auto fail = [&](slang::SourceRange where, std::string_view why) {
      issue(where, "unsupported-shared-net", absl::StrCat("the input port ", quoted(sym), " ", why), "declare the port inout when both sides may drive it");
    };
    std::string digits(static_cast<size_t>(use.net.bits), use.net.kind == Net_kind::pull1 ? '1' : use.net.kind == Net_kind::pull0 ? '0' : 'z');
    if (use.supply()) {
      fail(at(sym.location), "is a supply net");
      return;
    }
    for (const auto w : use.writers) {
      const auto& writer = writers[w];
      if (!writer.pull) {
        fail(writer.where, "is also driven inside the module");
        return;
      }
      if (!writer.exact || writer.strength.zero != Level::pull) {
        fail(writer.where, "has a pull whose bits or strength the parent does not learn");
        return;
      }
      for (auto bit = writer.lo; bit < std::min<int64_t>(writer.lo + writer.width, use.net.bits); ++bit) {
        auto& digit = digits[static_cast<size_t>(use.net.bits - 1 - bit)];
        const char to = writer.pull_up ? '1' : '0';
        digit = digit == 'z' || digit == to ? to : 'x';
      }
    }
    if (digits.find_first_not_of('z') == std::string::npos) {
      return;
    }
    if (!sym.getType().isIntegral()) {
      fail(at(sym.location), "has a pull and is not a vector");
      return;
    }
    out.in_pull.emplace(port_names.at(&sym), std::move(digits));
  }

  // An output whose pull, weak writer or wired net type the parent does not learn.
  void note_soft_outputs() {
    for (const auto* sym : outputs) {
      const auto kind = kind_of(*sym);
      if (kind != Net_kind::wire && !(kind == Net_kind::supply0 || kind == Net_kind::supply1)) {
        out.soft_out.insert(port_names.at(sym));
      }
    }
    for (const auto& w : writers) {
      if (!crosses_port(w.strength) || w.soft) {
        if (const auto port = port_names.find(w.net); port != port_names.end()) {
          out.soft_out.insert(port->second);
        }
      }
    }
  }

  void prepare() {
    collect_ports();
    walk(body);
    for (const auto& f : flows) {
      if (f.clocked) {
        registers.insert(f.dst);
      }
    }
    Symbol_set mixed;  // arrays with a driver that is not clocked: they are one flat value (Slang_context::split_mixed_state)
    for (const auto& w : process_writes) {
      if (!w.sym->getType().getCanonicalType().isUnpackedArray() || port_names.contains(w.sym)) {
        continue;
      }
      if (w.process != nullptr && edge_trigger_count(*w.process) > 0) {
        memories.insert(w.sym);
      } else if (w.process == nullptr || w.process->procedureKind != slang::ast::ProceduralBlockKind::Initial) {
        mixed.insert(w.sym);
      }
    }
    for (const auto* sym : mixed) {
      memories.erase(sym);
    }
  }

  // Nothing drives the wire `sym`, or it is a copy of such a wire.
  bool is_open(const ValueSymbol& sym, const absl::flat_hash_map<const ValueSymbol*, size_t>& writer_of, int depth = 0) {
    if (sym.kind != SymbolKind::Net || kind_of(sym) != Net_kind::wire || port_is_input(&sym) || pads.contains(&sym) || is_pair(sym) || depth > 64) {
      return false;
    }
    if (!written.contains(&sym)) {
      return true;
    }
    const auto it = writer_of.find(&sym);
    if (it == writer_of.end() || it->second == SIZE_MAX || writers[it->second].rhs == nullptr) {
      return false;
    }
    const auto& w = writers[it->second];
    const auto rhs = range_of(*w.rhs);
    return w.exact && w.lo == 0 && w.width == bits_of(sym.getType()) && w.strength == Strength{} && rhs.sym != nullptr && rhs.exact && rhs.lo == 0
           && rhs.width == w.width && rhs.width == bits_of(rhs.sym->getType()) && is_open(*rhs.sym, writer_of, depth + 1);
  }

  void run() {
    prepare();
    for (const auto& w : writers) {
      if (is_pair(*w.net) && !w.external) {
        out.pairs.at(port_names.at(w.net)).driven = true;
      }
    }
    out.wildcards |= std::any_of(cases.begin(), cases.end(), is_wildcard);
    const bool open = std::any_of(nets.begin(), nets.end(),
                                  [&](const auto* net) { return !written.contains(net) && kind_of(*net) == Net_kind::wire && !port_is_input(net); });
    out.open_nets |= open;
    if (open) {
      absl::flat_hash_map<const ValueSymbol*, size_t> writer_of;  // SIZE_MAX: several
      for (size_t w = 0; w < writers.size(); ++w) {
        if (const auto [it, added] = writer_of.try_emplace(writers[w].net, w); !added) {
          it->second = SIZE_MAX;
        }
      }
      for (const auto* sym : outputs) {
        if (is_open(*sym, writer_of)) {
          out.undriven_out.emplace(port_names.at(sym), true);
        }
      }
    }
    note_soft_outputs();
    auto uses = net_uses();
    for (const auto& use : uses) {
      out.open_nets |= use.uncovered && !use.input && kind_of(*use.sym) == Net_kind::wire;
      const auto port = port_names.find(use.sym);
      if (use.uncovered && port != port_names.end() && !pads.contains(use.sym) && kind_of(*use.sym) == Net_kind::wire) {
        out.undriven_out.emplace(port->second, false);
      }
    }
    for (const auto& use : uses) {
      if (use.input) {
        note_input(use);
      }
    }
    any_z |= open_wildcard();
    if (any_z || std::any_of(uses.begin(), uses.end(), [](const auto& u) { return u.candidate() || u.input; })) {
      decide(uses);
    }
    for (const auto& [port, companion] : out.out_drive) {
      out.undriven_out.erase(port);
    }
    for (const auto& [port, bits, where] : unconnected) {
      Bit_runs all;
      all.add(0, bits);
      if (ctx.release_scan(*port.body).carry(std::string(port.name), Kind::hidden, all).wild) {
        warn_wildcard(where);
      }
    }
    out.any_z = any_z;
  }

  static bool is_wildcard(const slang::ast::CaseStatement* c) {
    using slang::ast::CaseStatementCondition;
    return c->condition == CaseStatementCondition::WildcardJustZ || c->condition == CaseStatementCondition::WildcardXOrZ;
  }
  void warn_wildcard(slang::SourceRange where) {
    issue(where, "release-wildcard", "a bit that can be released reaches a wildcard comparison, which takes it as unknown",
          "in Verilog a released bit matches every item of a casez or casex: give the bit a value", true);
  }

  // A net that nothing drives, in a module with a casez or casex: it is z, and a z is a wildcard there.
  bool open_wildcard() const {
    return std::any_of(cases.begin(), cases.end(), is_wildcard) && std::any_of(nets.begin(), nets.end(), [&](const auto* net) {
             return !written.contains(net) && !pads.contains(net) && std::find(inputs.begin(), inputs.end(), net) == inputs.end();
           });
  }

  // ── flow of released bits ──
  std::vector<Moves> srcs;  // per flow
  absl::flat_hash_map<const ValueSymbol*, std::vector<size_t>> into, from;
  std::vector<std::pair<const slang::ast::Expression*, Moves>> sinks;       // actuals that must not release
  std::vector<std::pair<const slang::ast::Expression*, Moves>> wild_sinks;  // ... that a wildcard inside the instance reads

  void link() {
    if (any_z) {
      // A child that passes an input on hides its drive.
      for (const auto& kid : children) {
        if (kid.inputs.empty()) {
          continue;
        }
        const auto& through = ctx.release_through(*kid.body);
        for (const auto& [port, actual, tested] : kid.inputs) {
          if (tested) {
            sinks.emplace_back(actual, moves(*actual));  // the companion tells, but maybe not everywhere inside
            continue;
          }
          const auto it = through.find(port);
          if (it == through.end()) {
            continue;
          }
          if (it->second.sink) {
            sinks.emplace_back(actual, moves(*actual));
          }
          if (it->second.wild) {
            wild_sinks.emplace_back(actual, moves(*actual));
          }
          for (const auto& [name, target] : kid.outputs) {
            if (it->second.outputs.contains(std::string(name))) {
              for_each_target(
                  *target, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
                  [&](const slang::ast::Expression& part, int64_t) {
                    if (const auto r = range_of(part); r.sym != nullptr) {
                      flows.push_back({
                          r.sym, actual, 0, bits_of(*actual->type), true, r, Child_port{kid.body, name}
                      });
                    }
                  });
            }
          }
        }
      }
    }
    srcs.resize(flows.size());
    for (size_t f = 0; f < flows.size(); ++f) {
      auto& m = srcs[f];
      if (flows[f].src == nullptr) {
        m.z = true;
      } else {
        moves(*flows[f].src, flows[f].lo, flows[f].width, m);
      }
      if (flows[f].lost) {
        m.lost.insert(m.lost.end(), m.syms.begin(), m.syms.end());
        m.syms.clear();
      }
      into[flows[f].dst].push_back(f);
      for (const auto* list : {&m.syms, &m.lost}) {
        for (const auto* s : *list) {
          from[s].push_back(f);
        }
      }
    }
  }

  // Every symbol whose bits reach one of `roots`, with the drive or (`hidden`) also through a form that hides it. With
  // `wires` not through a register.
  Symbol_set reaching(std::vector<const ValueSymbol*> roots, bool hidden, bool wires = false) const {
    const auto stop = [&](const ValueSymbol* s) { return wires && registers.contains(s); };
    std::erase_if(roots, stop);
    Symbol_set seen(roots.begin(), roots.end());
    while (!roots.empty()) {
      const auto it = memories.contains(roots.back()) ? into.end() : into.find(roots.back());
      roots.pop_back();
      if (it == into.end()) {
        continue;
      }
      for (const auto f : it->second) {
        for (const auto* s : srcs[f].syms) {
          if (!stop(s) && seen.insert(s).second) {
            roots.push_back(s);
          }
        }
        for (const auto* s : srcs[f].lost) {
          if (hidden && seen.insert(s).second) {
            roots.push_back(s);
          }
        }
      }
    }
    return seen;
  }

  bool port_is_input(const ValueSymbol* sym) const { return std::find(inputs.begin(), inputs.end(), sym) != inputs.end(); }

  static bool any_in(const std::vector<const ValueSymbol*>& syms, const Symbol_set& set) {
    return std::any_of(syms.begin(), syms.end(), [&](const auto* s) { return set.contains(s); });
  }

  // Compared literally with a z digit.
  bool tests_z(const slang::ast::Expression& e) {
    if (const auto v = const_value(e)) {
      return v->countXs() == 0 && has_z(*v, 0, v->getBitWidth());  // an x digit never matches
    }
    return moves(e).z;
  }

  void add_moved(const slang::ast::Expression& e, std::vector<const ValueSymbol*>& roots) {
    const auto m = moves(e);
    roots.insert(roots.end(), m.syms.begin(), m.syms.end());
    roots.insert(roots.end(), m.lost.begin(), m.lost.end());
  }

  // What a test for a released bit looks at, and every other place where a released bit gives a known result.
  struct Tests {
    std::vector<const slang::ast::Expression*> z, reads, wild;
  };
  Tests tests() {
    Tests t;
    for (const auto& [l, r] : equalities) {
      auto& list = tests_z(*l) || tests_z(*r) ? t.z : t.reads;
      list.push_back(l);
      list.push_back(r);
    }
    for (const auto* c : cases) {
      const bool normal = c->condition == slang::ast::CaseStatementCondition::Normal;
      const bool z_selector = normal && tests_z(c->expr);
      bool z = false;
      auto& others = normal ? t.reads : t.wild;
      for (const auto& item : c->items) {
        for (const auto* e : item.expressions) {
          z |= normal && tests_z(*e);
          if (!const_value(*e)) {
            (z_selector ? t.z : others).push_back(e);  // a released bit matches a released one, and is a wildcard in casez and casex
          }
        }
      }
      if (c->condition != slang::ast::CaseStatementCondition::Inside) {
        (z ? t.z : others).push_back(&c->expr);
      }
    }
    t.reads.insert(t.reads.end(), two_state.begin(), two_state.end());
    t.z.insert(t.z.end(), tested_actuals.begin(), tested_actuals.end());
    t.reads.insert(t.reads.end(), pulled_actuals.begin(), pulled_actuals.end());
    return t;
  }

  // ── releases that a form hides, per bit ──
  // How a bit that may be released arrives: its drive tells, a form hid the release, a register stored such a bit as
  // unknown, so that it really drives, or nothing drives it, which the module only takes as unknown.
  enum class Kind : uint8_t { told, hidden, stored, open };
  static constexpr std::array<Kind, 4> kinds{Kind::told, Kind::hidden, Kind::stored, Kind::open};
  struct Open_bits {
    std::array<Bit_runs, 4> bits;             // by kind
    std::array<slang::SourceRange, 4> where;  // of the form
    Bit_runs& of(Kind k) { return bits[static_cast<size_t>(k)]; }
    const Bit_runs& of(Kind k) const { return bits[static_cast<size_t>(k)]; }
    slang::SourceRange& at(Kind k) { return where[static_cast<size_t>(k)]; }
    const slang::SourceRange& at(Kind k) const { return where[static_cast<size_t>(k)]; }
  };
  struct Hop {
    const ValueSymbol* dst;
    Moved bits;  // into dst
    slang::SourceRange where;
    bool clocked;
  };
  struct Child_hop {
    const Child* kid;
    std::string_view port;
    bool tested;
    Moved bits;  // into the port
    slang::SourceRange where;
  };
  struct Seed {
    const ValueSymbol* dst;
    int64_t lo, end;
    Kind kind;
    slang::SourceRange where;
  };
  absl::flat_hash_map<const ValueSymbol*, std::vector<Hop>> hops;
  absl::flat_hash_map<const ValueSymbol*, std::vector<Child_hop>> child_hops;
  std::vector<Child_hop> child_seeds;  // z digits at an input
  std::vector<Seed> seeds;             // the bits that the module itself or a child releases
  std::vector<Seed> pin_seeds;         // the tested inputs, which the outside may release
  bool outside_drives = false;         // the outside of every inout counts as driven
  absl::flat_hash_map<const ValueSymbol*, Open_bits> reached_bits;
  std::map<std::tuple<std::string, Kind, Bit_runs>, Carried> carried;                    // by input port
  std::array<std::optional<std::map<std::string, Open_bits, std::less<>>>, 2> own_outs;  // by `outside_drives`
  bool linked_bits = false;

  // A register keeps a release only when its companion can tell.
  static Kind stored(Kind kind, bool clocked) { return clocked && kind == Kind::hidden ? Kind::stored : kind; }
  static constexpr std::string_view inner_wildcard = "a wildcard comparison inside an instance";

  void link_bits(const Info& info);
  using Need = std::function<void(Kind, slang::SourceRange, std::string_view)>;
  void spread(const Info& info, std::vector<Seed> start, bool own, const Need& need);
  std::vector<Seed> targets(const slang::ast::Expression& target, const Bit_runs& bits, Kind kind, slang::SourceRange where);
  void look(const slang::ast::Expression& e, std::string_view what, const Need& need);
  void find_hidden();
  const Carried& carry(const std::string& port, Kind kind, const Bit_runs& bits);
  const Open_bits& own_out(std::string_view port, bool outside_driven);

  void decide(std::vector<Net_use>& uses);
  void check_processes();
  Through_map through();
  Symbol_set pads;  // of inout ports
};

void Slang_context::Release_scan::decide(std::vector<Net_use>& uses) {
  absl::flat_hash_map<const ValueSymbol*, Net_use*> use_of;
  for (auto& u : uses) {
    use_of.emplace(u.sym, &u);
  }
  link();

  const Symbol_set input_set(inputs.begin(), inputs.end());

  std::vector<const ValueSymbol*> z_tests, reads, wild;
  const auto looks = tests();
  for (const auto& [exprs, syms] : {std::pair(&looks.z, &z_tests), std::pair(&looks.reads, &reads), std::pair(&looks.wild, &wild)}) {
    for (const auto* e : *exprs) {
      add_moved(*e, *syms);
    }
  }
  const auto tested = reaching(z_tests, true);
  // Where the release of a net that nothing drives changes a known result: also the wildcards, and the nets with a pull or
  // several writers.
  auto open_roots = z_tests;
  open_roots.insert(open_roots.end(), wild.begin(), wild.end());
  for (const auto& use : uses) {
    if (use.candidate()) {
      open_roots.push_back(use.sym);
    }
  }
  const auto open_tested = reaching(std::move(open_roots), true);

  // ── what can release ──
  auto& rel = out.releases;
  std::vector<const ValueSymbol*> work;
  auto add = [&](const ValueSymbol* s) {
    if (rel.insert(s).second) {
      work.push_back(s);
    }
  };
  std::vector<bool> flow_rel(flows.size(), false);
  auto writer_rel
      = [&](size_t w) { return writers[w].releases || writers[w].strength.releases() || (writers[w].flow != SIZE_MAX && flow_rel[writers[w].flow]); };
  // `cond ? value : 'z` with a value that never releases, by flow.
  absl::flat_hash_map<size_t, Enable> enables;
  for (const auto& use : uses) {
    for (const auto w : use.candidate() ? use.writers : std::vector<size_t>{}) {
      if (const auto f = writers[w].flow; f != SIZE_MAX && flows[f].src != nullptr && srcs[f].z) {
        if (const auto enable = enable_of(*flows[f].src)) {
          enables.emplace(f, *enable);
        }
      }
    }
  }
  // Exactly one of the writers drives.
  const auto one_drives = [&](const std::vector<size_t>& piece) {
    std::vector<Enable> list;
    for (const auto w : piece) {
      const auto it = enables.find(writers[w].flow);
      if (it == enables.end() || writers[w].releases || !(writers[w].strength == Strength{})) {
        return false;
      }
      list.push_back(it->second);
    }
    return (list.size() == 2 && opposite(list[0], list[1])) || (list.size() > 1 && decoded(list, fold()));
  };
  auto reached = [&](const ValueSymbol* dst) {
    if (memories.contains(dst)) {
      return;
    }
    if (pads.contains(dst)) {
      out.open_pads.insert(port_names.at(dst));
      return;
    }
    const auto it = use_of.find(dst);
    if (it == use_of.end() || !it->second->candidate()) {
      add(dst);
      return;
    }
    const auto& use = *it->second;
    if (use.pulled() || use.supply()) {
      return;
    }
    for (const auto& piece : use.pieces) {
      if (!piece.empty() && std::all_of(piece.begin(), piece.end(), writer_rel) && !one_drives(piece)) {
        add(dst);
        return;
      }
    }
  };
  for (const auto* in : inputs) {
    const auto pull = out.in_pull.find(port_names.at(in));
    if (tested.contains(in) && (pull == out.in_pull.end() || pull->second.find('z') != std::string::npos)) {
      out.in_drive.emplace(port_names.at(in), companion_name(port_names.at(in)));
      add(in);
    }
  }
  for (const auto* net : nets) {
    if (!open_tested.contains(net) || input_set.contains(net) || pads.contains(net)) {
      continue;
    }
    const auto it = use_of.find(net);
    if (!written.contains(net) || (it != use_of.end() && it->second->uncovered && !it->second->pulled() && !it->second->supply())) {
      add(net);  // nothing drives some of its bits
    }
  }
  for (size_t f = 0; f < flows.size(); ++f) {
    flow_rel[f] = srcs[f].z;
  }
  for (size_t f = 0; f < flows.size(); ++f) {
    if (flow_rel[f]) {
      reached(flows[f].dst);
    }
  }
  while (!work.empty()) {
    const auto it = from.find(work.back());
    work.pop_back();
    if (it == from.end()) {
      continue;
    }
    for (const auto f : it->second) {
      if (any_in(srcs[f].syms, rel) && (enables.erase(f) != 0 || !flow_rel[f])) {
        flow_rel[f] = true;
        reached(flows[f].dst);
      }
    }
  }

  // ── nets that several writers define ──
  std::vector<const ValueSymbol*> roots(outputs.begin(), outputs.end());
  for (const auto* list : {&z_tests, &wild}) {
    roots.insert(roots.end(), list->begin(), list->end());
  }
  for (auto& use : uses) {
    const auto& sym = *use.sym;
    const bool release = std::any_of(use.writers.begin(), use.writers.end(), writer_rel);
    const auto where = use.writers.empty() ? at(sym.location) : writers[use.writers.back()].where;
    if (input_set.contains(&sym)) {
      continue;  // see note_input
    }
    const auto normal = [&](size_t w) { return writers[w].strength.zero >= Level::strong && writers[w].strength.one >= Level::strong; };
    if (use.inside && !use.inout && !use.supply() && std::all_of(use.pieces.begin(), use.pieces.end(), [&](const auto& piece) {
          return std::any_of(piece.begin(), piece.end(), [&](size_t w) { return normal(w) && !writer_rel(w) && !writers[w].soft && !writers[w].unknown; });
        })) {
      // Something always drives the net, so the pulls inside the instances never decide a bit.
      const auto inside = [&](size_t w) { return writers[w].inside; };
      std::erase_if(use.writers, inside);
      use.overlap = use.inside = false;
      for (auto& piece : use.pieces) {
        std::erase_if(piece, inside);
        use.overlap |= piece.size() > 1;
      }
    }
    const auto* net = sym.as_if<slang::ast::NetSymbol>();
    const auto net_kind = net != nullptr ? net->netType.netKind : slang::ast::NetType::Wire;
    if (net_kind == slang::ast::NetType::UserDefined && !use.writers.empty() && net->netType.getResolutionFunction() != nullptr) {
      issue(where, "unsupported-nettype", absl::StrCat("the net ", quoted(sym), " has a user-defined resolution function"));
      continue;
    }
    if (net_kind == slang::ast::NetType::TriReg && (use.overlap || release)) {
      issue(where, "unsupported-trireg", absl::StrCat("the trireg net ", quoted(sym), " would store a charge while no writer drives it"));
      continue;
    }
    if (!use.boxes.empty() && !use.writers.empty() && (release || use.overlap)) {
      issue(writers[use.boxes.front()].where, "unsupported-shared-net",
            absl::StrCat("a black box is connected to ", quoted(sym), ", which other writers share: it may drive the net too"), "provide the module source");
      continue;
    }
    if (use.supply()) {
      if (!use.writers.empty()) {
        issue(where, "unsupported-shared-net", absl::StrCat("the supply net ", quoted(sym), " has a writer"));
        continue;
      }
      use.shared = true;
    }
    const bool soft = std::any_of(use.writers.begin(), use.writers.end(), [&](size_t w) { return !normal(w) || writers[w].soft; });
    use.shared |= use.inout || use.overlap || use.inside || (use.pulled() && (use.uncovered || release || soft));
    if (!use.shared) {
      continue;
    }
    std::string why;
    if (std::any_of(use.writers.begin(), use.writers.end(), [&](size_t w) { return !writers[w].exact; })) {
      why = "a writer selects its bits at run time";
    } else if (net == nullptr || is_interface_net(sym)) {
      why = "it belongs to an interface";
    } else if (!sym.getType().isIntegral() && !sym.getType().getCanonicalType().isUnpackedArray()) {
      why = "its type is not a vector";
    } else {
      for (const auto& piece : use.pieces) {
        if ((piece.size() > 1 || use.pulled()) && std::any_of(piece.begin(), piece.end(), [&](size_t w) { return writers[w].soft; })) {
          why = "one writer is an output with a pull, a weak writer or a wired net type inside its module";
          break;
        }
        if (piece.size() < 2) {
          continue;
        }
        if (std::any_of(piece.begin(), piece.end(), [&](size_t w) { return writers[w].stub; })) {
          why = "one writer is a cell without a body, which may release it";
          break;
        }
        if (std::any_of(piece.begin(), piece.end(), [&](size_t w) { return writers[w].echo; })) {
          why = "one writer is an output that its module also reads, where it would not see the other writers";
          break;
        }
        if (std::any_of(piece.begin(), piece.end(), [&](size_t w) { return writers[w].pad; })) {
          why = "one writer is an inout port, and compile.slang.inout_as_driven does not keep when it releases the net";
          break;
        }
        if (std::any_of(piece.begin(), piece.end(), [&](size_t w) { return writers[w].unknown; })) {
          why = "one writer is an instance that leaves some of its output bits undriven";
          break;
        }
        const auto& s = writers[piece.front()].strength;
        if ((use.net.kind == Net_kind::wired_and || use.net.kind == Net_kind::wired_or)
            && std::any_of(piece.begin(), piece.end(), [&](size_t w) { return !(writers[w].strength == s); })) {
          why = "its writers have different strengths";
          break;
        }
      }
    }
    if (const auto inner = wired_inputs.find(&sym); why.empty() && use.overlap && inner != wired_inputs.end() && inner->second != use.net.kind) {
      why = "it is connected to a wand or wor input, which would change its resolution";
    }
    if (why.empty() && net_kind == slang::ast::NetType::UWire && use.overlap) {
      why = "a uwire takes one writer";
    }
    if (why.empty() && use.inout) {
      if (use.net.kind == Net_kind::wired_and || use.net.kind == Net_kind::wired_or) {
        why = "the inout port of an instance does not learn that the net is a wired one";
      }
      if (std::any_of(use.writers.begin(), use.writers.end(), [&](size_t w) { return writers[w].external; })
          && std::any_of(use.writers.begin(), use.writers.end(), [&](size_t w) { return !crosses_port(writers[w].strength); })) {
        why = "the strength of a pull or a weak writer does not cross an inout port";
      }
    }
    if (!why.empty()) {
      issue(where, "unsupported-shared-net", absl::StrCat("cannot resolve the writers of ", quoted(sym), ": ", why));
      use.shared = false;
      continue;
    }
    if (use.net.kind == Net_kind::wire) {
      for (auto piece : use.pieces) {
        std::erase_if(piece, [&](size_t w) { return writers[w].external; });
        if (piece.size() > 1 && std::none_of(piece.begin(), piece.end(), writer_rel)
            && std::all_of(piece.begin(), piece.end(), [&](size_t w) { return writers[w].strength == writers[piece.front()].strength; })) {
          issue(writers[piece[1]].where, "overlapping-packed-drivers",
                absl::StrCat("several writers always drive the same bits of ", quoted(sym), ": a bit is unknown where they differ"),
                "give every bit one writer, or let a writer release it", true);
          break;
        }
      }
    }
    out.shared.emplace(&sym, use.net);
    for (const auto w : use.writers) {
      if (writers[w].flow != SIZE_MAX) {
        const auto& m = srcs[writers[w].flow];
        roots.insert(roots.end(), m.syms.begin(), m.syms.end());
        roots.insert(roots.end(), m.lost.begin(), m.lost.end());
      }
    }
  }

  // ── what needs a companion ──
  // A comparison with 0 and 1 uses the drive of a net, but it is not worth a second register.
  auto needed = reaching(reads, false, true);
  needed.merge(reaching(roots, false));
  roots.insert(roots.end(), reads.begin(), reads.end());
  const auto needed_hidden = reaching(std::move(roots), true);
  for (const auto* s : rel) {
    if (needed.contains(s)) {
      out.tracked.insert(s);
    }
  }
  check_processes();
  for (const auto* o : outputs) {
    if (rel.contains(o)) {
      out.out_drive.emplace(port_names.at(o), companion_name(port_names.at(o)));
    }
  }
  for (const auto& r : accesses) {
    if (r.sym->kind == SymbolKind::Net && rel.contains(r.sym)) {
      if (const auto port = port_names.find(r.sym); port != port_names.end() && out.out_drive.contains(port->second)) {
        out.echo_out.insert(port->second);
      }
    }
  }

  // ── a drive that gets lost on the way ──
  auto hidden = rel;
  work.assign(rel.begin(), rel.end());
  while (!work.empty()) {
    const auto it = from.find(work.back());
    work.pop_back();
    if (it == from.end()) {
      continue;
    }
    for (const auto f : it->second) {
      const auto use = use_of.find(flows[f].dst);
      if ((use == use_of.end() || !use->second->candidate()) && !memories.contains(flows[f].dst) && hidden.insert(flows[f].dst).second) {
        work.push_back(flows[f].dst);
      }
    }
  }
  // Whole symbols are enough to find that nothing gets lost, the usual case.
  bool lost = std::any_of(children.begin(), children.end(), [&](const auto& kid) {
    const auto& info = ctx.release_info(*kid.body);
    return !info.hidden_out.empty() || (info.open_nets && std::any_of(kid.outputs.begin(), kid.outputs.end(), [&](const auto& output) {
                                          const auto* sym = lhs_base_symbol(*output.second);
                                          return sym == nullptr || needed_hidden.contains(sym);
                                        }));
  });
  for (size_t f = 0; f < flows.size() && !lost; ++f) {
    lost = needed_hidden.contains(flows[f].dst) && flows[f].src != nullptr
           && (any_in(srcs[f].lost, hidden) || srcs[f].lost_z || (flows[f].lost && srcs[f].z) || (srcs[f].z && !srcs[f].lost.empty()));
  }
  for (const auto* list : {&sinks, &wild_sinks}) {
    lost
        |= std::any_of(list->begin(), list->end(), [&](const auto& s) { return s.second.z || any_in(s.second.syms, hidden) || any_in(s.second.lost, hidden); });
  }
  if (lost) {
    find_hidden();
  }
  // The signals of an interface have no companion. Another module that shares the interface would not learn of the release.
  for (const auto* s : rel) {
    if (is_interface_net(*s) && (out.tracked.contains(s) || shared_interfaces.contains(enclosing_body(*s)))) {
      issue(at(s->location), "unsupported-release-interface", absl::StrCat("the interface signal ", quoted(*s), " can release"));
    }
  }
  for (const auto* s : tested) {
    if (is_interface_net(*s) && !rel.contains(s) && shared_interfaces.contains(enclosing_body(*s))) {
      issue(at(s->location), "unsupported-release-interface",
            absl::StrCat("the interface signal ", quoted(*s), " is tested for z, and another module that shares the interface may drive it"));
    }
  }
  std::stable_sort(out.issues.begin(), out.issues.end(), [](const Issue& a, const Issue& b) { return a.where.start() < b.where.start(); });
}

// A variable that can release and that several processes assign: each of them only sees its own writes.
void Slang_context::Release_scan::check_processes() {
  struct Part {
    int64_t lo, end;
    size_t owner;  // the process
    const Access* first;
  };
  absl::flat_hash_map<const ValueSymbol*, std::vector<Part>> parts;
  absl::flat_hash_map<const slang::ast::ProceduralBlockSymbol*, size_t> order;  // of the processes
  for (const auto& w : process_writes) {
    if (out.releases.contains(w.sym)) {
      const auto owner = order.try_emplace(w.process, order.size()).first->second;
      const auto bits = bits_of(w.sym->getType());
      parts[w.sym].push_back({w.range.exact ? w.range.lo : 0, w.range.exact ? w.range.lo + w.range.width : bits, owner, &w});
    }
  }
  // One entry per run of bits of a process.
  absl::flat_hash_set<const ValueSymbol*> split;  // written by more than one process
  for (auto& [sym, list] : parts) {
    std::stable_sort(list.begin(), list.end(), [](const Part& x, const Part& y) { return std::tie(x.owner, x.lo) < std::tie(y.owner, y.lo); });
    std::vector<Part> runs;
    for (const auto& p : list) {
      if (!runs.empty() && runs.back().owner == p.owner && p.lo <= runs.back().end) {
        runs.back().end = std::max(runs.back().end, p.end);
        runs.back().first = std::min(runs.back().first, p.first);
      } else {
        runs.push_back(p);
      }
    }
    if (runs.front().owner != runs.back().owner) {
      split.insert(sym);
    }
    list = std::move(runs);
  }
  absl::flat_hash_set<const ValueSymbol*> reported;
  for (const auto& w : process_writes) {
    if (split.erase(w.sym) == 0) {
      continue;
    }
    auto runs = parts.at(w.sym);
    std::stable_sort(runs.begin(), runs.end(), [](const Part& x, const Part& y) { return x.lo < y.lo; });
    for (size_t i = 1; i < runs.size(); ++i) {
      if (runs[i].lo < runs[i - 1].end) {  // the runs of one process do not touch, so these are two processes
        issue(std::max(runs[i].first, runs[i - 1].first)->where, "unsupported-shared-net",
              absl::StrCat("several processes assign the variable ", quoted(*w.sym),
                           ", and one can release it: a variable keeps the last value, it does not combine its writers"),
              "let each process assign its own variable, and connect them to one net");
        reported.insert(w.sym);
        break;
      }
      runs[i].end = std::max(runs[i].end, runs[i - 1].end);
    }
  }
  for (const auto& r : accesses) {
    const auto owner = order.find(r.process);
    const auto it = parts.find(r.sym);
    if (r.process == nullptr || owner == order.end() || it == parts.end() || !out.tracked.contains(r.sym) || reported.contains(r.sym) || !r.range.exact) {
      continue;
    }
    const auto same = [&](const Part& p) { return p.owner == owner->second; };
    if (std::any_of(it->second.begin(), it->second.end(), same) && std::none_of(it->second.begin(), it->second.end(), [&](const Part& p) {
          return same(p) && p.lo <= r.range.lo && r.range.lo + r.range.width <= p.end;
        })) {
      reported.insert(r.sym);
      issue(r.where, "unsupported-release-form",
            absl::StrCat("a process assigns some bits of the variable ", quoted(*r.sym), ", which can release, and reads bits that it does not assign"),
            "split the variable, or read it in another process");
    }
  }
}

void Slang_context::Release_scan::link_bits(const Info& info) {
  if (std::exchange(linked_bits, true)) {
    return;
  }
  const auto bits_from = [&](const slang::ast::Expression& e, int64_t lo, int64_t width, Place to) {
    std::vector<Moved> bits;
    Moves m;
    m.bits = &bits;
    moves(e, lo, width, m, to);
    return bits;
  };
  for (const auto& flow : flows) {
    const auto all = bits_of(flow.dst->getType());
    if (flow.src != nullptr && flow.child) {
      continue;  // through a child: `carry` asks it
    }
    const auto base = flow.lost || (flow.to && !flow.to->exact) ? Place{0, all} : Place{flow.to ? flow.to->lo : 0, -1};
    if (flow.src != nullptr) {
      for (auto& m : bits_from(*flow.src, flow.lo, flow.width, base)) {
        m.lost |= flow.lost;
        if (m.sym != nullptr) {
          hops[m.sym].push_back({flow.dst, m, flow.src->sourceRange, flow.clocked});
        } else {
          seeds.push_back(
              {flow.dst, m.to.at, m.to.at + std::max<int64_t>(m.to.span, 1), stored(m.lost ? Kind::hidden : Kind::told, flow.clocked), flow.src->sourceRange});
        }
      }
      continue;
    }
    const bool told = flow.child && flow.child->body != nullptr && ctx.release_info(*flow.child->body).out_drive.contains(flow.child->name);
    Bit_runs released;
    if (told) {
      released = ctx.release_scan(*flow.child->body).own_out(flow.child->name, flow.child->closed).of(Kind::told);
    } else {
      released.add(flow.lo, flow.lo + flow.width);
    }
    for (const auto& [lo, end] : released.within(flow.lo, flow.lo + flow.width)) {
      const auto to = base.sub(lo - flow.lo);
      seeds.push_back({flow.dst, to.at, to.at + (to.span < 0 ? end - lo : to.span), Kind::told, at(flow.dst->location)});
    }
  }
  for (const auto& kid : children) {
    for (const auto& [port, actual, tested] : kid.inputs) {
      for (const auto& m : bits_from(*actual, 0, bits_of(*actual->type), {0, -1})) {
        (m.sym != nullptr ? child_hops[m.sym] : child_seeds).push_back({&kid, port, tested, m, actual->sourceRange});
      }
    }
    const auto& child_info = ctx.release_info(*kid.body);
    const auto& not_told = child_info.hidden_out;
    for (const auto& [port, target] : kid.outputs) {
      const auto open = child_info.undriven_out.find(port);
      if (child_info.open_nets && (open == child_info.undriven_out.end() || !open->second)) {
        const auto& bits = ctx.release_scan(*kid.body).own_out(port, false);
        for (const auto& seed : targets(*target, bits.of(Kind::open), Kind::open, bits.at(Kind::open))) {
          seeds.push_back(seed);
        }
      }
    }
    for (const auto& [port, target] : kid.outputs) {
      if (const auto it = not_told.find(port); it != not_told.end()) {
        for (const auto kind : {Kind::hidden, Kind::stored}) {
          const auto& from_child = kind == Kind::hidden ? it->second.hidden : it->second.stored;
          for (const auto& seed : targets(*target, from_child.bits, kind, from_child.where)) {
            seeds.push_back(seed);
          }
        }
      }
    }
  }
  for (const auto* in : inputs) {
    if (info.in_drive.contains(port_names.at(in))) {
      pin_seeds.push_back({in, 0, bits_of(in->getType()), Kind::told, at(in->location)});
    }
  }
  absl::flat_hash_map<const ValueSymbol*, Bit_runs> driven;
  for (const auto& w : writers) {
    const auto all = bits_of(w.net->getType());
    driven[w.net].add(w.exact ? w.lo : 0, w.exact ? w.lo + w.width : all);
  }
  for (const auto* net : nets) {
    if (kind_of(*net) == Net_kind::wire && !port_is_input(net) && !pads.contains(net)) {
      const auto kind = info.releases.contains(net) ? Kind::told : Kind::open;
      int64_t next = 0;
      const auto all = bits_of(net->getType());
      const auto it = driven.find(net);
      for (const auto& [lo, end] : it != driven.end() ? it->second.within(0, all) : std::vector<Bit_runs::Run>{}) {
        seeds.push_back({net, next, lo, kind, at(net->location)});
        next = end;
      }
      seeds.push_back({net, next, all, kind, at(net->location)});
    }
  }
}

// The bits of a child's output, where the connection puts them.
std::vector<Slang_context::Release_scan::Seed> Slang_context::Release_scan::targets(const slang::ast::Expression& target, const Bit_runs& bits, Kind kind,
                                                                                    slang::SourceRange where) {
  std::vector<Seed> list;
  for_each_target(
      target, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
      [&](const slang::ast::Expression& part, int64_t lo) {
        const auto r = range_of(part);
        if (r.sym == nullptr) {
          return;
        }
        for (const auto& [first, end] : bits.within(lo, lo + bits_of(*part.type))) {
          list.push_back({r.sym, r.exact ? r.lo + first - lo : 0, r.exact ? r.lo + end - lo : bits_of(r.sym->getType()), kind, where});
        }
      });
  return list;
}

// Follows the bits of `start`, and with `own` what the module releases, into `reached_bits`. A shared net that would count a hidden
// release as a driver, and a child that would, is a `need`.
void Slang_context::Release_scan::spread(const Info& info, std::vector<Seed> start, bool own, const Need& need) {
  link_bits(info);
  reached_bits.clear();
  std::vector<const ValueSymbol*> work;
  const auto land = [&](const Seed& s) {
    if (s.end <= s.lo || memories.contains(s.dst)) {
      return;
    }
    if (s.kind != Kind::told && info.shared.contains(s.dst)) {
      need(s.kind, s.where, absl::StrCat("the shared net ", quoted(*s.dst)));
      return;
    }
    if (s.kind == Kind::told && (!info.releases.contains(s.dst) || (outside_drives && is_pair(*s.dst)))) {
      return;
    }
    auto& bits = reached_bits[s.dst];
    if (bits.of(s.kind).empty()) {
      bits.at(s.kind) = s.where;
    }
    if (bits.of(s.kind).add(s.lo, s.end)) {
      work.push_back(s.dst);
    }
  };
  const auto ask = [&](const Child_hop& hop, Kind kind, const Bit_runs& bits) {
    if (bits.empty()) {
      return;
    }
    const auto& result = ctx.release_scan(*hop.kid->body).carry(std::string(hop.port), kind, bits);
    for (const auto to : {Kind::hidden, Kind::stored}) {
      const auto& reach = to == Kind::hidden ? result.hidden : result.stored;
      if (reach.sink) {
        need(to, hop.where, {});
      }
      if (result.wild) {
        need(to, hop.where, inner_wildcard);
      }
      for (const auto& [port, target] : hop.kid->outputs) {
        if (const auto it = reach.outputs.find(port); it != reach.outputs.end()) {
          for (const auto& seed : targets(*target, it->second, to, hop.where)) {
            land(seed);
          }
        }
      }
    }
  };
  // The bits that `runs` of the source become.
  const auto moved = [](const Moved& m, const Bit_runs& runs) {
    Bit_runs to;
    for (const auto& [lo, end] : runs.within(m.from, m.from + m.width)) {
      const auto place = m.to.sub(lo - m.from);
      to.add(place.at, place.at + (place.span < 0 ? end - lo : place.span));
    }
    return to;
  };
  if (own) {
    start.insert(start.end(), seeds.begin(), seeds.end());
    for (const auto& hop : child_seeds) {
      Bit_runs bits;
      bits.add(hop.bits.to.at, hop.bits.to.at + std::max<int64_t>(hop.bits.to.span, 1));
      ask(hop, hop.tested && !hop.bits.lost ? Kind::told : Kind::hidden, bits);
    }
  }
  for (const auto& s : start) {
    land(s);
  }
  while (!work.empty()) {
    const auto* sym = work.back();
    work.pop_back();
    const auto bits = reached_bits.at(sym);  // a copy: the map grows
    if (const auto it = hops.find(sym); it != hops.end()) {
      for (const auto& hop : it->second) {
        for (const auto kind : kinds) {
          const bool hides = kind == Kind::told && hop.bits.lost;
          const auto landed = moved(hop.bits, bits.of(kind));  // named: runs() refers into it
          for (const auto& [lo, end] : landed.runs()) {
            if (kind != Kind::open || !hop.clocked) {
              land({hop.dst, lo, end, stored(hides ? Kind::hidden : kind, hop.clocked), kind == Kind::told ? hop.where : bits.at(kind)});
            }
          }
        }
      }
    }
    if (const auto it = child_hops.find(sym); it != child_hops.end()) {
      for (const auto& hop : it->second) {
        auto in = moved(hop.bits, bits.of(Kind::hidden));
        if (hop.tested && !hop.bits.lost) {
          ask(hop, Kind::told, moved(hop.bits, bits.of(Kind::told)));
        } else {
          const auto told = moved(hop.bits, bits.of(Kind::told));
          for (const auto& [lo, end] : told.runs()) {
            in.add(lo, end);
          }
        }
        ask(hop, Kind::hidden, in);
        ask(hop, Kind::stored, moved(hop.bits, bits.of(Kind::stored)));
      }
    }
  }
}

// Reports a bit of `e` whose release the drive does not tell.
void Slang_context::Release_scan::look(const slang::ast::Expression& e, std::string_view what, const Need& need) {
  std::vector<Moved> bits;
  Moves m;
  m.bits = &bits;
  moves(e, 0, bits_of(*e.type), m);
  for (const auto& b : bits) {
    if (b.sym == nullptr) {
      if (b.lost) {
        need(Kind::hidden, e.sourceRange, what);
      }
      continue;
    }
    const auto it = reached_bits.find(b.sym);
    if (it == reached_bits.end()) {
      continue;
    }
    for (const auto kind : kinds) {
      if ((kind != Kind::told || b.lost) && !it->second.of(kind).within(b.from, b.from + b.width).empty()) {
        need(kind == Kind::told ? Kind::hidden : kind, kind == Kind::told ? e.sourceRange : it->second.at(kind), what);
      }
    }
  }
}

// Reports the hidden releases that something in this module, or a pin of the top, has to know. For an output of any other
// module the parent decides.
void Slang_context::Release_scan::find_hidden() {
  constexpr std::string_view hint = "connect the net directly, or read it through logic that does not need the released state";
  std::set<std::pair<slang::SourceLocation, std::string>> seen;
  constexpr std::string_view wildcard = "a wildcard comparison";
  const Need need = [&](Kind kind, slang::SourceRange where, std::string_view what) {
    if (!seen.emplace(where.start(), what).second) {
      return;
    }
    if (what == wildcard || what == inner_wildcard) {
      warn_wildcard(where);
      return;
    }
    if (kind == Kind::stored) {
      issue(where, "release-storage",
            absl::StrCat("a register stores a released bit as unknown, and it drives ", what.empty() ? "a shared net inside this instance" : what),
            "release the net after the register, or give the bit a value", true);
      return;
    }
    issue(where, "unsupported-release-form",
          what.empty() ? std::string("a net that can release feeds an input that the instance passes on to another such net")
                       : absl::StrCat("a released bit can reach ", what, " through a form that hides it"),
          hint);
  };
  spread(out, {}, true, need);
  const Need hidden_only = [&](Kind kind, slang::SourceRange where, std::string_view what) {
    if (kind == Kind::hidden) {
      need(kind, where, what);
    }
  };
  const auto looks = tests();
  for (const auto* e : looks.z) {
    look(*e, "a test for z", need);
  }
  for (const auto* e : looks.wild) {
    look(*e, wildcard, need);
  }
  for (const auto* e : looks.reads) {
    look(*e, "a comparison", hidden_only);
  }
  for (const auto* o : outputs) {
    const auto it = reached_bits.find(o);
    if (it == reached_bits.end()) {
      continue;
    }
    const auto& bits = it->second;
    if (is_top_body(body)) {
      for (const auto kind : {Kind::hidden, Kind::stored}) {
        if (!bits.of(kind).empty()) {
          need(kind, bits.at(kind), absl::StrCat("the output ", quoted(*o)));
        }
      }
    } else if (!bits.of(Kind::hidden).empty() || !bits.of(Kind::stored).empty()) {
      out.hidden_out.emplace(port_names.at(o), Hidden_out{
                                                   {bits.of(Kind::hidden), bits.at(Kind::hidden)},
                                                   {bits.of(Kind::stored), bits.at(Kind::stored)}
      });
    }
  }
  // A pin of the top is two-state for everything but a test for z. For any other module the parent asks.
  if (is_top_body(body) && !pin_seeds.empty()) {
    spread(out, pin_seeds, false, [](Kind, slang::SourceRange, std::string_view) {});
    for (const auto* e : looks.z) {
      look(*e, "a test for z", need);
    }
  }
}

// Where bits of an input go that may be released although the module takes them as driven.
const Carried& Slang_context::Release_scan::carry(const std::string& port, Kind kind, const Bit_runs& bits) {
  const auto [slot, added] = carried.try_emplace({port, kind, bits});
  if (!added) {
    return slot->second;
  }
  const auto& info = ctx.release_info(body);
  Carried result;
  for (const auto* in : inputs) {
    if (port_names.at(in) != port) {
      continue;
    }
    const Need need = [&](Kind k, slang::SourceRange, std::string_view what) {
      if (what == inner_wildcard) {
        result.wild = true;
      } else {
        (k == Kind::hidden ? result.hidden : result.stored).sink = true;
      }
    };
    if (kind != Kind::told && written.contains(in)) {  // a driver that the parent's net overrides only while something else drives it
      need(kind, {}, {});
    }
    std::vector<Seed> start;
    for (const auto& [lo, end] : bits.runs()) {
      start.push_back({in, lo, end, kind, at(in->location)});
    }
    spread(info, std::move(start), false, need);
    const auto looks = tests();
    for (const auto* e : looks.z) {
      look(*e, {}, need);
    }
    for (const auto* e : looks.wild) {
      look(*e, inner_wildcard, need);
    }
    for (const auto* o : outputs) {
      if (const auto it = reached_bits.find(o); it != reached_bits.end()) {
        for (const auto k : {Kind::hidden, Kind::stored}) {
          if (!it->second.of(k).empty()) {
            (k == Kind::hidden ? result.hidden : result.stored).outputs.emplace(port_names.at(o), it->second.of(k));
          }
        }
      }
    }
  }
  slot->second = std::move(result);
  return slot->second;
}

// The bits of an output that the module may release, by kind. With `outside_driven` its inouts are pins, which something always drives.
const Slang_context::Release_scan::Open_bits& Slang_context::Release_scan::own_out(std::string_view port, bool outside_driven) {
  auto& all = own_outs[outside_driven ? 1 : 0];
  if (!all) {
    all.emplace();
    const auto& info = ctx.release_info(body);
    link_bits(info);
    outside_drives = outside_driven;
    spread(info, pin_seeds, true, [](Kind, slang::SourceRange, std::string_view) {});
    outside_drives = false;
    for (const auto* o : outputs) {
      const auto it = reached_bits.find(o);
      all->emplace(port_names.at(o), it != reached_bits.end() ? it->second : Open_bits{});
    }
  }
  static const Open_bits none;
  const auto it = all->find(port);
  return it != all->end() ? it->second : none;
}

Through_map Slang_context::Release_scan::through() {
  prepare();
  any_z = true;  // look through the children as well
  link();
  const auto& info = ctx.release_info(body);
  Through_map result;
  std::vector<const ValueSymbol*> wild;
  for (const auto* e : tests().wild) {
    add_moved(*e, wild);
  }
  for (const auto* in : inputs) {
    const auto& name = port_names.at(in);
    if (info.in_drive.contains(name)) {
      continue;
    }
    Through t;
    Symbol_set seen{in};
    std::vector<const ValueSymbol*> work{in};
    while (!work.empty()) {
      const auto* s = work.back();
      work.pop_back();
      if (s != in) {
        t.sink |= info.shared.contains(s);
        if (const auto port = port_names.find(s); port != port_names.end()) {
          if (info.out_drive.contains(port->second)) {
            t.sink = true;
          } else if (!pads.contains(s)) {
            t.outputs.insert(port->second);
          }
        }
      }
      if (const auto it = from.find(s); it != from.end()) {
        for (const auto f : it->second) {
          if (!memories.contains(flows[f].dst) && seen.insert(flows[f].dst).second) {
            work.push_back(flows[f].dst);
          }
        }
      }
    }
    // A driver that the parent's net overrides only while something else drives it.
    t.sink |= written.contains(in);
    for (const auto& [actual, m] : sinks) {
      t.sink |= any_in(m.syms, seen) || any_in(m.lost, seen);
    }
    for (const auto& [actual, m] : wild_sinks) {
      t.wild |= any_in(m.syms, seen) || any_in(m.lost, seen);
    }
    t.wild |= any_in(wild, seen);
    if (t.sink || t.wild || !t.outputs.empty()) {
      result.emplace(name, std::move(t));
    }
  }
  return result;
}

const Info& Slang_context::release_info(const slang::ast::InstanceBodySymbol& body) {
  if (const auto it = release_infos_.find(&body); it != release_infos_.end()) {
    return *it->second;
  }
  release_infos_.emplace(&body, std::make_unique<Info>());  // a reference back to a body being analyzed finds nothing
  Release_scan scan(*this, body);
  scan.run();
  auto& slot = release_infos_.at(&body);
  *slot = std::move(scan.out);
  return *slot;
}

// The analysis of a body, for questions about single bits.
Slang_context::Release_scan& Slang_context::release_scan(const slang::ast::InstanceBodySymbol& body) {
  auto& slot = release_scans_[&body];
  if (slot == nullptr) {
    auto scan = std::make_shared<Release_scan>(*this, body);
    scan->prepare();
    release_scans_[&body] = scan;
    return *scan;
  }
  return *slot;
}

const Through_map& Slang_context::release_through(const slang::ast::InstanceBodySymbol& body) {
  if (const auto it = release_throughs_.find(&body); it != release_throughs_.end()) {
    return *it->second;
  }
  release_throughs_.emplace(&body, std::make_unique<Through_map>());
  Release_scan scan(*this, body);
  auto result = scan.through();
  auto& slot = release_throughs_.at(&body);
  *slot = std::move(result);
  return *slot;
}

// ── drives ──────────────────────────────────────────────────────────────────

Drive Slang_context::uniform_drive(int bits, std::string cond, const slang::ast::Expression* enable, bool active_low) {
  if (cond == "true" || cond == "1") {
    return Drive::ones(bits);
  }
  if (cond == "false" || cond == "0") {
    return Drive::zero(bits);
  }
  return {.bits = bits, .kind = Drive::Kind::uniform, .v = std::move(cond), .enable = enable, .active_low = active_low};
}

Drive Slang_context::mask_drive(int bits, std::string mask) {
  if (bits == 1) {
    return uniform_drive(1, std::move(mask));
  }
  return {.bits = bits, .kind = Drive::Kind::mask, .v = std::move(mask)};
}

Drive Slang_context::digit_drive(const slang::SVInt& value) {
  const auto bits = static_cast<int>(value.getBitWidth());
  std::vector<uint64_t> words(static_cast<size_t>((bits + 63) / 64), 0);
  int driven = 0;
  for (int i = 0; i < bits; ++i) {
    if (value[i].value != slang::logic_t::Z_VALUE) {
      words[static_cast<size_t>(i / 64)] |= uint64_t{1} << (i % 64);
      ++driven;
    }
  }
  if (driven == bits) {
    return Drive::ones(bits);
  }
  return driven == 0 ? Drive::zero(bits) : Drive{.bits = bits, .kind = Drive::Kind::mask, .v = words_text(words)};
}

// The drive of a constant as a number: 1 where the digit is not z.
slang::SVInt Slang_context::drive_digits(const slang::SVInt& value) {
  const auto bits = value.getBitWidth();
  std::vector<uint8_t> bytes((bits + 7) / 8, 0);
  for (slang::bitwidth_t i = 0; i < bits; ++i) {
    if (value[static_cast<int32_t>(i)].value != slang::logic_t::Z_VALUE) {
      bytes[i / 8] |= static_cast<uint8_t>(1U << (i % 8));
    }
  }
  return slang::SVInt(bits, std::as_bytes(std::span(bytes)), false);
}

std::string Slang_context::drive_bits(const Drive& d) {
  switch (d.kind) {
    case Drive::Kind::ones   : return mask_text(d.bits);
    case Drive::Kind::zero   : return "0";
    case Drive::Kind::mask   : return d.v;
    case Drive::Kind::uniform: break;
  }
  if (d.bits == 1) {
    return to_int_value(d.v);
  }
  return emit_mux(booleanize(d.v), mask_text(d.bits), "0", d.bits, false);
}

Drive Slang_context::drive_and(const Drive& a, const Drive& b) {
  if (a.none() || b.full()) {
    return a;
  }
  if (b.none() || a.full()) {
    return b;
  }
  if (a.kind == Drive::Kind::uniform && b.kind == Drive::Kind::uniform) {
    return uniform_drive(a.bits, mark_bool(builder_.create_log_and_stmts(booleanize(a.v), booleanize(b.v))));
  }
  return mask_drive(a.bits, builder_.create_bit_and_stmts(drive_bits(a), drive_bits(b)));
}

Drive Slang_context::drive_or(const Drive& a, const Drive& b) {
  if (a.full() || b.none()) {
    return a;
  }
  if (b.full() || a.none()) {
    return b;
  }
  if (a.kind == Drive::Kind::uniform && b.kind == Drive::Kind::uniform) {
    return uniform_drive(a.bits, mark_bool(builder_.create_log_or_stmts(booleanize(a.v), booleanize(b.v))));
  }
  return mask_drive(a.bits, builder_.create_bit_or_stmts({drive_bits(a), drive_bits(b)}));
}

Drive Slang_context::drive_not(const Drive& d) {
  switch (d.kind) {
    case Drive::Kind::ones   : return Drive::zero(d.bits);
    case Drive::Kind::zero   : return Drive::ones(d.bits);
    case Drive::Kind::mask   : return mask_drive(d.bits, builder_.create_bit_not_stmts(d.v, d.bits));
    case Drive::Kind::uniform: break;
  }
  return uniform_drive(d.bits, mark_bool(builder_.create_log_not_stmts(booleanize(d.v))), d.enable, !d.active_low);
}

Drive Slang_context::drive_slice(const Drive& d, int64_t lo, int bits) {
  if (d.kind != Drive::Kind::mask) {
    auto r = d;
    r.bits = bits;
    return r;
  }
  if (lo == 0 && bits == d.bits) {
    return d;
  }
  return mask_drive(bits, extract_field(d.v, lo, bits));
}

Drive Slang_context::drive_concat(const std::vector<Drive>& lsb_first) {
  std::vector<Drive> parts;
  int bits = 0;
  for (const auto& d : lsb_first) {
    if (d.bits <= 0) {
      continue;
    }
    bits += d.bits;
    // Neighbors with the same single enable stay one enable.
    if (!parts.empty() && parts.back().kind == d.kind && d.kind != Drive::Kind::mask && parts.back().v == d.v) {
      parts.back().bits += d.bits;
    } else {
      parts.push_back(d);
    }
  }
  if (parts.empty()) {
    return Drive::ones(bits);
  }
  if (parts.size() == 1) {
    return parts.front();
  }
  std::vector<Lnast_builder::Concat_lane> lanes;
  for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
    lanes.push_back({drive_bits(*it), it->bits});
  }
  return mask_drive(bits, builder_.create_concat_stmts(lanes));
}

// The drive of a value converted from `d.bits` bits: a sign extension copies the sign bit's, a zero extension drives.
Drive Slang_context::drive_resize(const Drive& d, bool from_signed, int bits) {
  if (bits <= d.bits) {
    return drive_slice(d, 0, bits);
  }
  auto top = Drive::ones(bits - d.bits);
  if (from_signed) {
    top = drive_slice(d, d.bits - 1, 1);
    top.bits = bits - d.bits;
  }
  return drive_concat({d, top});
}

std::string Slang_context::unknown_text(int bits) { return absl::StrCat("0ub", std::string(static_cast<size_t>(std::max(bits, 1)), '?')); }

// `v` with the bits `d` does not drive unknown.
std::string Slang_context::unknown_where_released(const std::string& v, const Drive& d) {
  switch (d.kind) {
    case Drive::Kind::ones   : return v;
    case Drive::Kind::zero   : return unknown_text(d.bits);
    case Drive::Kind::uniform: return emit_mux(booleanize(d.v), v, unknown_text(d.bits), d.bits, false);
    case Drive::Kind::mask   : break;
  }
  return builder_.create_bit_xor_stmts(builder_.create_bit_and_stmts(v, d.v),
                                       builder_.create_bit_and_stmts(builder_.create_bit_not_stmts(d.v, d.bits), unknown_text(d.bits)));
}

// ── companions ──────────────────────────────────────────────────────────────

const ValueSymbol& Slang_context::drive_symbol(const ValueSymbol& sym) {
  if (const auto it = drive_sym_.find(&sym); it != drive_sym_.end()) {
    return *it->second;
  }
  const auto& name = drive_names_.emplace_back(absl::StrCat(sym.name, "__drive"));
  const auto* var = sym.as_if<slang::ast::VariableSymbol>();
  const auto lifetime = var != nullptr ? var->lifetime : slang::ast::VariableLifetime::Static;
  auto& own = drive_symbols_.emplace_back(std::make_unique<slang::ast::VariableSymbol>(name, sym.location, lifetime));
  own->setType(body_->getCompilation().getType(static_cast<slang::bitwidth_t>(tinfo(sym.getType()).bits), slang::ast::IntegralFlags::FourState));
  own->setParent(*sym.getParentScope());
  drive_sym_.emplace(&sym, own.get());
  return *own;
}

void Slang_context::note_release_ports() {
  const auto unit = builder_.lnast->get_top_module_name();
  const auto& info = *rel_;
  for (const auto* p : info.empty() && info.in_pull.empty() ? std::span<const slang::ast::Symbol* const>{} : body_->getPortList()) {
    const auto* port = p->as_if<slang::ast::PortSymbol>();
    const auto* sym = port != nullptr && port->internalSymbol != nullptr ? port->internalSymbol->as_if<ValueSymbol>() : nullptr;
    if (sym != nullptr && (info.tracked.contains(sym) || info.shared.contains(sym) || info.in_pull.contains(port->name))) {
      release_flat_ports_.insert(absl::StrCat(unit, "\x1f", port->name));
    }
  }
  for (const auto& i : info.issues) {
    if (i.warning) {
      emit_warning(i.where, i.code, "unsupported", i.message, i.hint);
    } else {
      emit_unsupported(i.where, i.code, i.message, i.hint);
    }
  }
}

void Slang_context::emit_drive_port(const slang::ast::PortSymbol& port, const Lnast_nid& tuple, const Lnast_nid& entry, const std::string& var_name) {
  const bool is_out = port_is_output(port);
  const auto& names = is_out ? rel_->out_drive : rel_->in_drive;
  const auto it = names.find(port.name);
  if (it == names.end() || port.internalSymbol == nullptr) {
    return;
  }
  if (!is_out && is_top_body(*body_)) {
    emit_note(
        at(port.location), "release-input-companion", "io",
        absl::StrCat("the top input '", port.name, "' is compared with z: the added input '", it->second, "' says which of its bits are driven"),
        absl::StrCat("a testbench or a parent sets '", it->second, "' to 1 where it drives '", port.name, "'; the printed Verilog reads it from the pin"));
  }
  const auto& comp = drive_symbol(port.internalSymbol->as<ValueSymbol>());
  const auto lname = ref_name_of_raw(it->second);
  sym_lname_.emplace(&comp, lname);
  used_names_.insert(it->second);
  declared_.insert(&comp);
  (is_out ? output_syms_ : input_syms_).insert(&comp);
  auto& ln = *builder_.lnast;
  ln.add_port_attr(entry, var_name, "drive", lname);
  ln.set_pending_srcid(mint_loc(port.location));
  auto e = ln.add_child(tuple, Lnast_ntype::create_store());
  ln.add_child(e, Lnast_node::create_ref(lname));
  ln.add_child(e, Lnast_node::create_const("nil"));
  emit_prim_type_int(e, tinfo(comp.getType()).bits, false);
  if (is_out) {
    auto st = ln.add_child(e, Lnast_ntype::create_stages());
    ln.add_child(st, Lnast_node::create_const("nil"));
    ln.add_child(st, Lnast_node::create_const("nil"));
  }
  ln.set_pending_srcid(hhds::SourceId_invalid);
}

// Runs once the storage of every variable is decided and before the registers are declared.
void Slang_context::prepare_drive_state() {
  std::vector<const ValueSymbol*> order(rel_->tracked.begin(), rel_->tracked.end());
  std::sort(order.begin(), order.end(), sym_emit_less);
  for (const auto* sym : order) {
    if (!reg_syms_.contains(sym)) {
      continue;
    }
    if (is_memory_array(*sym)) {
      memories_.insert(sym);
      continue;
    }
    if (bit_regs_.contains(sym) || packed_mem_regs_.contains(sym) || split_state_.contains(sym)) {
      emit_unsupported(sym->location, "unsupported-release-storage",
                       absl::StrCat("the register '", sym->name, "' can hold a released bit in a form --reader slang cannot keep"),
                       "register the value and its enable separately, and release the net with a continuous assign");
      continue;
    }
    const auto& comp = drive_symbol(*sym);
    reg_syms_.insert(&comp);
    if (latch_syms_.contains(sym)) {
      latch_syms_.insert(&comp);
      latch_writer_count_[&comp] = latch_writer_count_[sym];
    }
    if (edge_control_syms_.contains(sym)) {
      emit_unsupported(sym->location, "unsupported-release-storage", absl::StrCat("the clock or reset '", sym->name, "' can release"));
    }
    if (const auto it = reg_init_vals_.find(sym); it != reg_init_vals_.end()) {
      reg_init_vals_[&comp] = mask_text(tinfo(comp.getType()).bits);
    }
    if (!sym_lname_.contains(&comp)) {
      sym_lname_[&comp] = suffixed_ref_of(lname_of(*sym), "__drive");
    }
  }
}

void Slang_context::mirror_drive_writes(absl::flat_hash_set<const ValueSymbol*>& syms) {
  if (rel_ == nullptr || rel_->tracked.empty()) {
    return;
  }
  std::vector<const ValueSymbol*> add;
  for (const auto* s : syms) {
    if (rel_->tracked.contains(s) && drive_sym_.contains(s)) {
      add.push_back(drive_sym_.at(s));
    }
  }
  syms.insert(add.begin(), add.end());
}

// A variable that is declared where it is first used takes its companion along.
void Slang_context::declare_local_drive(const ValueSymbol& sym) {
  if (!is_tracked(sym) || is_module_level(sym) || reg_syms_.contains(&sym) || input_syms_.contains(&sym) || output_syms_.contains(&sym)) {
    return;
  }
  const auto& comp = drive_symbol(sym);
  if (!declared_.insert(&comp).second) {
    return;
  }
  if (!sym_lname_.contains(&comp)) {
    sym_lname_[&comp] = suffixed_ref_of(lname_of(sym), "__drive");
  }
  const auto bits = tinfo(comp.getType()).bits;
  builder_.create_declare_stmts(lname_of(comp), "mut", int_max_str(bits, false), int_min_str(bits, false));
  builder_.create_assign_stmts(lname_of(comp), mask_text(bits));  // a variable nothing wrote is unknown, not released
}

void Slang_context::declare_release_nets(const slang::ast::Scope& scope) {
  if (rel_ == nullptr || rel_->empty()) {
    return;
  }
  const auto one = [&](const ValueSymbol& sym) {
    const auto shared = rel_->shared.find(&sym);
    const bool tracked = is_tracked(sym);
    if (shared == rel_->shared.end() && !tracked) {
      return;
    }
    set_pending_loc(sym.location);
    if (shared != rel_->shared.end()) {
      const auto ti = tinfo(sym.getType());
      net_pieces_[&sym];
      release_wires_.insert(&sym);
      declared_.insert(&sym);
      wire_syms_.insert(&sym);
      const auto name = lname_of(sym);
      const auto& ct = sym.getType().getCanonicalType();
      if (ct.isUnpackedArray()) {
        if (!flat_port_syms_.contains(&sym)) {
          flat_net_info(sym);
        }
      } else if (shared->second.cuts.size() > 2 && ti.bits > 1 && is_plain_scalar_net(sym)) {
        // The writers cover different bits: one wire per bit, so that a bit may depend on another bit.
        auto& bits = packed_wire_bits_[&sym];
        for (int bit = 0; bit < ti.bits; ++bit) {
          auto leaf = suffixed_ref_of(name, livehd::bus_name::bit("", bit));
          builder_.create_declare_stmts(leaf, "wire", "1", "0");
          bits.push_back(std::move(leaf));
        }
      }
      builder_.create_declare_stmts(name, "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
      if (const auto pair = pair_ports_.find(&sym); pair != pair_ports_.end()) {
        const auto& in = pair->second.rest;
        const auto pins = in.in_drive.empty() ? Level::pin : Level::strong;
        net_pieces_[&sym].push_back({
            .lo = 0,
            .width = ti.bits,
            .value = to_pattern(in.in, ti.bits, ti.is_signed),
            .drive = in.in_drive.empty() ? Drive::ones(ti.bits) : mask_drive(ti.bits, in.in_drive),
            .strength = {pins, pins},
            .where = at(sym.location),
            .owner = Piece::outside
        });
      }
    }
    if (tracked && !reg_syms_.contains(&sym) && !input_syms_.contains(&sym)) {
      const auto& comp = drive_symbol(sym);
      const auto bits = tinfo(comp.getType()).bits;
      if (!sym_lname_.contains(&comp)) {
        sym_lname_[&comp] = suffixed_ref_of(lname_of(sym), "__drive");
      }
      const auto name = lname_of(comp);
      declared_.insert(&comp);
      wire_syms_.insert(&comp);
      release_wires_.insert(&comp);
      builder_.create_declare_stmts(name, "wire", int_max_str(bits, false), int_min_str(bits, false));
      if (shared == rel_->shared.end()) {
        // Every writer updates the accumulator. A net starts released, a variable starts unknown.
        auto acc = suffixed_ref_of(name, "__acc");
        builder_.create_declare_stmts(acc, "mut", int_max_str(bits, false), int_min_str(bits, false));
        builder_.create_assign_stmts(acc, sym.kind == SymbolKind::Net ? std::string("0") : mask_text(bits));
        drive_acc_.emplace(&comp, std::move(acc));
      }
    }
    clear_pending_loc();
  };
  std::function<void(const slang::ast::Scope&)> walk = [&](const slang::ast::Scope& sc) {
    for (const auto& member : sc.members()) {
      const auto saved = genblk_prefix_;
      if (member.kind == SymbolKind::GenerateBlock) {
        const auto& gen = member.as<slang::ast::GenerateBlockSymbol>();
        if (!gen.isUninstantiated) {
          if (!gen.name.empty() || gen.getParentScope()->asSymbol().kind != SymbolKind::GenerateBlockArray) {
            genblk_prefix_ = absl::StrCat(saved, gen.getExternalName(), "_");
          }
          walk(gen);
        }
      } else if (member.kind == SymbolKind::GenerateBlockArray) {
        const auto& arr = member.as<slang::ast::GenerateBlockArraySymbol>();
        for (const auto* entry : arr.entries) {
          genblk_prefix_ = absl::StrCat(saved, arr.getExternalName(), "_",
                                        entry->arrayIndex != nullptr ? entry->arrayIndex->toString() : std::to_string(entry->constructIndex), "_");
          walk(*entry);
        }
      } else if (member.kind == SymbolKind::Net || member.kind == SymbolKind::Variable) {
        one(member.as<ValueSymbol>());
      }
      genblk_prefix_ = saved;
    }
  };
  walk(scope);
}

// An unpacked array of nets, kept as one flat bus like an array port.
void Slang_context::flat_net_info(const ValueSymbol& sym) {
  const auto& ct = sym.getType().getCanonicalType();
  if (ct.kind != SymbolKind::FixedSizeUnpackedArrayType || !ct.as<slang::ast::FixedSizeUnpackedArrayType>().elementType.getCanonicalType().isIntegral()) {
    emit_unsupported(sym.location, "unsupported-shared-net", absl::StrCat("the net array '", sym.name, "' has several writers and more than one dimension"));
    return;
  }
  const auto& arr = ct.as<slang::ast::FixedSizeUnpackedArrayType>();
  const auto ei = tinfo(arr.elementType);
  Mem_info mi;
  mi.lower = arr.range.lower();
  mi.upper = arr.range.upper();
  mi.descending = arr.range.isDescending();
  mi.elem_bits = ei.bits;
  mi.elem_signed = ei.is_signed;
  mi.size = arr.range.width();
  flat_port_syms_.insert(&sym);
  mem_info_.emplace(&sym, mi);
}

void Slang_context::redirect_drive_writes(const absl::flat_hash_set<const ValueSymbol*>& writes,
                                          std::vector<std::pair<const slang::ast::Symbol*, std::string>>& restore) {
  if (drive_acc_.empty()) {
    return;
  }
  for (const auto* w : writes) {
    const auto comp = drive_sym_.find(w);
    if (comp == drive_sym_.end()) {
      continue;
    }
    if (const auto acc = drive_acc_.find(comp->second); acc != drive_acc_.end()) {
      restore.emplace_back(comp->second, sym_lname_[comp->second]);
      sym_lname_[comp->second] = acc->second;
    }
  }
}

// ── the drive of an expression ──────────────────────────────────────────────

Drive Slang_context::lower_drive(const slang::ast::Expression& e) {
  const auto bits = tinfo(*e.type).bits;
  if (rel_ == nullptr || bits <= 0) {
    return Drive::ones(bits);
  }
  const auto fold = [this](const slang::ast::Expression& x) { return try_eval_int(x); };
  const auto elements = [&](std::span<const slang::ast::Expression* const> ops) {
    std::vector<Drive> parts;
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
      parts.push_back(lower_drive(**it));
    }
    return drive_concat(parts);
  };
  // An element of a constant array, selected by a constant.
  const auto constant_element = [&]() -> std::optional<Drive> {
    if (const auto* base = lhs_base_symbol(e); base != nullptr && Release_scan::is_constant_symbol(*base)) {
      if (const auto cv = try_eval(e); cv && cv->isInteger()) {
        return digit_drive(cv->integer());
      }
    }
    return std::nullopt;
  };
  switch (e.kind) {
    case ExpressionKind::IntegerLiteral              :
    case ExpressionKind::UnbasedUnsizedIntegerLiteral: {
      const auto cv = try_eval(e);
      return cv && cv->isInteger() ? digit_drive(cv->integer()) : Drive::ones(bits);
    }
    case ExpressionKind::NamedValue       :
    case ExpressionKind::HierarchicalValue: {
      const auto& sym = interface_signal(e.as<slang::ast::ValueExpressionBase>().symbol);
      if (sym.kind == SymbolKind::Parameter || sym.kind == SymbolKind::EnumValue || is_scope_const_variable(sym)) {
        if (const auto cv = try_eval(e); cv && cv->isInteger()) {
          return digit_drive(cv->integer());
        }
        return Drive::ones(bits);
      }
      if (!is_tracked(sym)) {
        return Drive::ones(bits);
      }
      if (!declared_.contains(&sym) && !input_syms_.contains(&sym)) {
        declare_value_symbol(sym, false);
      }
      return mask_drive(bits, read_symbol(drive_symbol(sym), e.sourceRange));
    }
    case ExpressionKind::Conversion: {
      const auto& conv = e.as<slang::ast::ConversionExpression>();
      const auto& op = conv.operand();
      if (!conv.type->isFourState() || op.kind == ExpressionKind::Streaming) {
        return Drive::ones(bits);
      }
      if (op.kind == ExpressionKind::IntegerLiteral || op.kind == ExpressionKind::UnbasedUnsizedIntegerLiteral) {
        const auto cv = try_eval(e);
        return cv && cv->isInteger() ? digit_drive(cv->integer()) : Drive::ones(bits);
      }
      return drive_resize(lower_drive(op), extends_sign(conv), bits);
    }
    case ExpressionKind::Concatenation              : return elements(e.as<slang::ast::ConcatenationExpression>().operands());
    case ExpressionKind::SimpleAssignmentPattern    :
    case ExpressionKind::StructuredAssignmentPattern:
    case ExpressionKind::ReplicatedAssignmentPattern: return elements(static_cast<const slang::ast::AssignmentPatternExpressionBase&>(e).elements());
    case ExpressionKind::Replication                : {
      const auto one = lower_drive(e.as<slang::ast::ReplicationExpression>().concat());
      if (one.bits <= 0) {
        return Drive::ones(bits);
      }
      return drive_concat(std::vector<Drive>(static_cast<size_t>(bits / one.bits), one));
    }
    case ExpressionKind::MemberAccess: {
      if (const auto digits = constant_element()) {
        return *digits;
      }
      const auto r = Release_scan::range_of(e, fold);
      if (r.sym == nullptr) {
        const auto& ma = e.as<slang::ast::MemberAccessExpression>();
        if (const auto* field = ma.member.as_if<slang::ast::FieldSymbol>(); field != nullptr && bit_layout_type(*ma.value().type)) {
          return drive_slice(lower_drive(ma.value()), field_bit_offset(*ma.value().type, *field), bits);
        }
      }
      if (r.sym == nullptr || !r.exact) {
        return selected_drive(e);
      }
      return is_tracked(*r.sym) ? drive_slice(mask_drive(tinfo(r.sym->getType()).bits, read_symbol(drive_symbol(*r.sym), e.sourceRange)), r.lo, bits)
                                : Drive::ones(bits);
    }
    case ExpressionKind::ElementSelect:
    case ExpressionKind::RangeSelect  : {
      if (const auto digits = constant_element()) {
        return *digits;
      }
      const auto& value
          = e.kind == ExpressionKind::ElementSelect ? e.as<slang::ast::ElementSelectExpression>().value() : e.as<slang::ast::RangeSelectExpression>().value();
      const auto off = Release_scan::select_offset(e, fold);
      if (!off) {
        return selected_drive(e);
      }
      const auto whole = lower_drive(value);
      if (*off >= 0 && *off + bits <= whole.bits) {
        return drive_slice(whole, *off, bits);
      }
      // The bits outside read as unknown.
      std::vector<Drive> parts;
      for (int i = 0; i < bits; ++i) {
        parts.push_back(*off + i >= 0 && *off + i < whole.bits ? drive_slice(whole, *off + i, 1) : Drive::ones(1));
      }
      return drive_concat(parts);
    }
    case ExpressionKind::ConditionalOp: {
      const auto& c = e.as<slang::ast::ConditionalExpression>();
      if (const auto taken = const_condition(c)) {
        return lower_drive(*taken ? c.left() : c.right());
      }
      const auto a = lower_drive(c.left());
      const auto b = lower_drive(c.right());
      if (a.kind == b.kind && a.v == b.v) {
        return a;
      }
      const auto cond = uniform_drive(bits, lower_condition(c), c.conditions.size() == 1 ? c.conditions[0].expr.get() : nullptr);
      if (a.kind != Drive::Kind::mask && b.kind != Drive::Kind::mask) {
        if (a.full() && b.none()) {
          return cond;
        }
        return drive_or(drive_and(cond, a), drive_and(drive_not(cond), b));
      }
      return mask_drive(bits, emit_mux(booleanize(cond.v), drive_bits(a), drive_bits(b), bits, false));
    }
    case ExpressionKind::Assignment: return lower_drive(e.as<slang::ast::AssignmentExpression>().right());
    case ExpressionKind::MinTypMax : return lower_drive(e.as<slang::ast::MinTypMaxExpression>().selected());
    case ExpressionKind::Call      : {
      const auto& call = e.as<slang::ast::CallExpression>();
      if (call.isSystemCall()) {
        const auto name = call.getSubroutineName();
        return (name == "$signed" || name == "$unsigned") && call.arguments().size() == 1 ? lower_drive(*call.arguments()[0]) : Drive::ones(bits);
      }
      const auto* ret = std::get<0>(call.subroutine)->returnValVar;
      if (ret == nullptr || !is_tracked(*ret)) {
        return Drive::ones(bits);
      }
      if (memo_ == nullptr || !memo_->calls.contains(&e)) {
        call_drives_.erase(&e);  // of an earlier run of the same statement
        (void)lower_rvalue(e);
      }
      const auto it = call_drives_.find(&e);
      if (it == call_drives_.end()) {  // the whole call folded
        const auto cv = try_eval(e);
        return cv && cv->isInteger() ? digit_drive(cv->integer()) : Drive::ones(bits);
      }
      return it->second;
    }
    default: return Drive::ones(bits);
  }
}

// A select at a position known at run time: the same select on the companion.
Drive Slang_context::selected_drive(const slang::ast::Expression& e) {
  const auto bits = tinfo(*e.type).bits;
  const auto* base = lhs_base_symbol(e);
  if (base == nullptr || !is_tracked(*base)) {
    const auto* value = e.kind == ExpressionKind::ElementSelect ? &e.as<slang::ast::ElementSelectExpression>().value()
                        : e.kind == ExpressionKind::RangeSelect ? &e.as<slang::ast::RangeSelectExpression>().value()
                                                                : nullptr;
    const bool digits
        = base != nullptr && Release_scan::is_constant_symbol(*base)
          && Release_scan::any_digit_z(base->kind == SymbolKind::Parameter ? base->as<slang::ast::ParameterSymbol>().getValue() : slang::ConstantValue{});
    if (digits || (value != nullptr && !lower_drive(*value).full())) {
      emit_unsupported(e.sourceRange, "unsupported-release-form", "a bit that can be released is selected at a position known only at run time",
                       "assign the value to a variable first, and select from that");
    }
    return Drive::ones(bits);
  }
  struct Uses : slang::ast::ASTVisitor<Uses, slang::ast::VisitFlags::AllGood> {
    const ValueSymbol* sym = nullptr;
    int n = 0;
    void handle(const slang::ast::ValueExpressionBase& v) { n += &interface_signal(v.symbol) == sym ? 1 : 0; }
  } uses;
  uses.sym = base;
  e.visit(uses);
  if (uses.n != 1) {
    emit_unsupported(e.sourceRange, "unsupported-release-form", absl::StrCat("a released bit of '", base->name, "' is selected by the net itself"));
    return Drive::ones(bits);
  }
  if (!declared_.contains(base) && !input_syms_.contains(base)) {
    declare_value_symbol(*base, false);
  }
  const auto name = read_symbol(drive_symbol(*base), e.sourceRange);
  auto saved = sym_lname_.at(base);
  auto wires = packed_wire_bits_.extract(base);
  auto value = blocking_values_.extract(base);
  sym_lname_[base] = name;
  auto v = to_pattern(to_int_value(lower_rvalue(e)), bits, tinfo(*e.type).is_signed);
  sym_lname_[base] = std::move(saved);
  if (!wires.empty()) {
    packed_wire_bits_.insert(std::move(wires));
  }
  if (!value.empty()) {
    blocking_values_.insert(std::move(value));
  }
  return mask_drive(bits, std::move(v));
}

// The value (unsigned) and the drive of `e` together: `en ? a : 'z` is `a`, driven by `en`.
void Slang_context::lower_released(const slang::ast::Expression& e, std::string& v, Drive& d) {
  const auto ti = tinfo(*e.type);
  if (e.kind == ExpressionKind::Conversion) {
    const auto& conv = e.as<slang::ast::ConversionExpression>();
    const auto& op = conv.operand();
    if (conv.type->isFourState() && op.kind == ExpressionKind::ConditionalOp && bit_layout_type(*op.type) && tinfo(*op.type).bits == ti.bits) {
      lower_released(op, v, d);
      return;
    }
  }
  if (e.kind == ExpressionKind::ConditionalOp) {
    const auto& c = e.as<slang::ast::ConditionalExpression>();
    const auto taken = const_condition(c);
    if (taken) {
      lower_released(*taken ? c.left() : c.right(), v, d);
      return;
    }
    const auto released = [&](const slang::ast::Expression& arm) {
      const auto cv = try_eval(arm);
      return cv && cv->isInteger() && digit_drive(cv->integer()).none();
    };
    const bool l = released(c.left()), r = released(c.right());
    if (l != r) {
      auto en = uniform_drive(ti.bits, lower_condition(c), c.conditions.size() == 1 ? c.conditions[0].expr.get() : nullptr);
      if (l) {
        en = drive_not(en);
      }
      lower_released(l ? c.right() : c.left(), v, d);
      d = drive_and(en, d);
      return;
    }
  }
  v = to_pattern(to_int_value(lower_rvalue(e)), ti.bits, ti.is_signed);
  d = lower_drive(e);
}

// ── writers ─────────────────────────────────────────────────────────────────

bool Slang_context::is_release_target(const slang::ast::Expression& lhs) const {
  if (rel_ == nullptr || rel_->empty()) {
    return false;
  }
  bool hit = false;
  for_each_target(
      lhs, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
      [&](const slang::ast::Expression& part, int64_t) {
        const auto* sym = lhs_base_symbol(part);
        hit |= sym != nullptr && (is_tracked(*sym) || rel_->shared.contains(sym));
      });
  return hit;
}

void Slang_context::store_drive(const slang::ast::Expression& lhs, const Drive& d) {
  if (lhs.kind == ExpressionKind::Conversion) {
    store_drive(lhs.as<slang::ast::ConversionExpression>().operand(), d);
    return;
  }
  if (lhs.kind == ExpressionKind::Concatenation || lhs.kind == ExpressionKind::SimpleAssignmentPattern) {
    auto all = d;
    if (all.kind == Drive::Kind::mask || all.kind == Drive::Kind::uniform) {
      auto tmp = builder_.create_lnast_tmp();  // a part must not see what another part stored
      builder_.create_assign_stmts(tmp, drive_bits(all));
      all = mask_drive(all.bits, std::move(tmp));
    }
    for_each_target(
        lhs, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
        [&](const slang::ast::Expression& part, int64_t lo) { store_drive(part, drive_slice(all, lo, tinfo(*part.type).bits)); });
    return;
  }
  const auto* sym = lhs_base_symbol(lhs);
  if (sym == nullptr || !is_tracked(*sym) || rel_->shared.contains(sym)) {
    return;
  }
  if (!declared_.contains(sym) && !input_syms_.contains(sym)) {
    declare_value_symbol(*sym, false);
  }
  const auto& comp = drive_symbol(*sym);
  // A process sees its own writes in order; a structural writer only updates the accumulator.
  std::optional<std::string> saved;
  if (const auto acc = drive_acc_.find(&comp); acc != drive_acc_.end() && sym_lname_[&comp] != acc->second) {
    saved = sym_lname_[&comp];
    sym_lname_[&comp] = acc->second;
  }
  if (lhs.kind == ExpressionKind::NamedValue || lhs.kind == ExpressionKind::HierarchicalValue) {
    note_write(comp, current_assign_nonblocking_, lhs.sourceRange.start());
    builder_.create_assign_stmts(write_target_of(comp), drive_bits(d));
  } else if (Packed_lv lv; !sym->getType().getCanonicalType().isUnpackedArray() && resolve_packed_lvalue(lhs, lv)) {
    lv.base = &comp;
    lv.is_signed = false;
    emit_packed_rmw(lv, drive_bits(d), lhs.sourceRange);
  } else {
    const auto r = Release_scan::range_of(lhs, [this](const slang::ast::Expression& x) { return try_eval_int(x); });
    if (r.exact && r.lo >= 0 && r.lo + r.width <= tinfo(comp.getType()).bits) {
      note_write(comp, current_assign_nonblocking_, lhs.sourceRange.start());
      builder_.create_set_mask_stmts(write_target_of(comp), drive_bits(d), std::to_string(r.lo), std::to_string(r.lo + r.width));
    } else {
      emit_unsupported(lhs.sourceRange, "unsupported-release-form",
                       absl::StrCat("an element of '", sym->name, "' that can release is written at an index known only at run time"));
    }
  }
  if (saved) {
    sym_lname_[&comp] = std::move(*saved);
  }
}

// One structural writer: `v` is the unsigned value over the width of `lhs`.
void Slang_context::write_structural(const slang::ast::Expression& lhs, const std::string& v, const Drive& d, Strength strength, slang::SourceRange where) {
  const bool followed = for_each_target(
      lhs, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
      [&](const slang::ast::Expression& part, int64_t lo) {
        const auto ti = tinfo(*part.type);
        const auto* sym = lhs_base_symbol(part);
        auto value = lo == 0 && ti.bits == d.bits ? v : extract_field(v, lo, ti.bits);
        auto driven = drive_slice(d, lo, ti.bits);
        if (!part.type->isFourState() && !driven.full()) {
          // The connection converts to a two-state type: a released bit is 0.
          value = driven.none() ? std::string("0") : builder_.create_bit_and_stmts(value, drive_bits(driven));
          driven = Drive::ones(ti.bits);
        }
        if (sym != nullptr && rel_->shared.contains(sym)) {
          const auto r = Release_scan::range_of(part, [this](const slang::ast::Expression& x) { return try_eval_int(x); });
          if (!r.exact) {
            emit_unsupported(part.sourceRange, "unsupported-shared-net", absl::StrCat("cannot resolve the writers of '", sym->name, "'"));
            return;
          }
          net_pieces_[sym].push_back({r.lo, r.width, std::move(value), std::move(driven), strength, where, pair_owner_, lo});
          return;
        }
        if (strength.releases()) {
          // `(strong0, highz1)`: a 1 releases the net.
          const bool one = strength.zero == Level::highz;  // the value it does drive
          driven = drive_and(driven, one ? mask_drive(ti.bits, value) : drive_not(mask_drive(ti.bits, value)));
          value = one ? mask_text(ti.bits) : std::string("0");
        }
        value = unknown_where_released(value, driven);
        store_drive(part, driven);
        assign_to(part, ti.is_signed ? fit_wrap(value, ti.bits, true) : value);
      });
  if (!followed) {
    emit_unsupported(lhs.sourceRange, "unsupported-release-form", "a streaming concatenation cannot write a net that can release");
  }
}

void Slang_context::write_released(const slang::ast::Expression& lhs, const slang::ast::Expression& rhs, Strength strength, slang::SourceRange where,
                                   const std::string* precomputed) {
  const Eval_once once(*this);
  std::string v;
  Drive d;
  const auto ti = tinfo(*rhs.type);
  if (precomputed != nullptr) {
    v = to_pattern(*precomputed, ti.bits, ti.is_signed);
    d = lower_drive(rhs);
  } else {
    lower_released(rhs, v, d);
  }
  write_structural(lhs, v, d, strength, where);
}

bool Slang_context::write_released_assign(const slang::ast::ContinuousAssignSymbol& ca, const slang::ast::AssignmentExpression& assign,
                                          const std::string* precomputed) {
  const auto strength = strength_of(ca.getDriveStrength());
  if (!strength.releases() && !is_release_target(assign.left())) {
    return false;
  }
  if (!Release_scan::is_self_copy(assign.left(), assign.right(), [this](const slang::ast::Expression& x) { return try_eval_int(x); })) {
    current_assign_nonblocking_ = false;
    write_released(assign.left(), assign.right(), strength, assign.sourceRange, precomputed);
  }
  return true;
}

bool Slang_context::write_released_init(const slang::ast::NetSymbol& net) {
  const auto strength = strength_of(net.getDriveStrength());
  if (!strength.releases() && !is_tracked(net) && (rel_ == nullptr || !rel_->shared.contains(&net))) {
    return false;
  }
  current_assign_nonblocking_ = false;
  const slang::ast::NamedValueExpression lhs(net, net.getInitializer()->sourceRange);
  write_released(lhs, *net.getInitializer(), strength, net.getInitializer()->sourceRange, nullptr);
  return true;
}

// The output of a gate that always drives.
void Slang_context::write_gate(const slang::ast::PrimitiveInstanceSymbol& gate, const slang::ast::Expression& conn, const std::string& value) {
  const auto& target = output_target(conn);
  const auto strength = strength_of(gate);
  if (!strength.releases() && !is_release_target(target)) {
    const auto ti = tinfo(*target.type);
    assign_to(target, materialize_conversion(value, 1, false, ti.bits, ti.is_signed));
    return;
  }
  write_structural(target, value, Drive::ones(1), strength, at(gate.location));
}

// A gate that releases or pulls a net. False for any other gate.
bool Slang_context::lower_release_gate(const slang::ast::PrimitiveInstanceSymbol& gate) {
  const auto name = gate.primitiveType.name;
  const auto ports = gate.getPortConnections();
  if (is_pull_gate(name)) {
    auto strength = strength_of(gate);
    strength.zero = strength.one = std::max(strength.zero, strength.one);
    for (const auto* conn : ports) {
      const auto& target = output_target(*conn);
      const auto* sym = lhs_base_symbol(target);
      if (sym != nullptr && input_syms_.contains(sym)) {
        continue;  // the parent's driver is stronger
      }
      write_structural(target, name == "pullup" ? mask_text(tinfo(*target.type).bits) : std::string("0"), Drive::ones(tinfo(*target.type).bits), strength,
                       at(gate.location));
    }
    return true;
  }
  if (!is_tristate_gate(name) || ports.size() != 3) {
    return false;
  }
  auto v = fit_wrap(to_int_value(lower_rvalue(*ports[1])), 1, false);
  if (name.starts_with("notif")) {
    v = builder_.create_bit_not_stmts(v, 1);
  }
  auto en = uniform_drive(1, booleanize(fit_wrap(to_int_value(lower_rvalue(*ports[2])), 1, false)), ports[2]);
  if (name.ends_with('0')) {
    en = drive_not(en);
  }
  write_structural(output_target(*ports[0]), v, en, strength_of(gate), at(gate.location));
  return true;
}

// ── resolution ──────────────────────────────────────────────────────────────

namespace {
// Exactly one of the two enables holds.
bool complementary(const Drive& a, const Drive& b) {
  if (a.kind != Drive::Kind::uniform || b.kind != Drive::Kind::uniform || a.enable == nullptr || b.enable == nullptr) {
    return false;
  }
  return opposite({a.enable, a.active_low}, {b.enable, b.active_low});
}
}  // namespace

std::pair<std::string, Drive> Slang_context::resolve_writers(Net_kind kind, int bits, const std::vector<Piece>& writers) {
  if (kind == Net_kind::supply0 || kind == Net_kind::supply1) {
    return {kind == Net_kind::supply1 ? mask_text(bits) : std::string("0"), Drive::ones(bits)};
  }
  struct Part {
    std::string v;
    Drive d;
    Level level;
  };
  std::vector<Part> parts;
  for (const auto& w : writers) {
    const auto s = w.strength;
    if (s.zero == s.one) {
      parts.push_back({w.value, w.drive, s.zero});
      continue;
    }
    // A writer that drives a 1 and a 0 with different strengths is two writers of one value each.
    const auto ones = mask_drive(bits, w.value);
    if (s.one != Level::highz) {
      parts.push_back({mask_text(bits), drive_and(w.drive, ones), s.one});
    }
    if (s.zero != Level::highz) {
      parts.push_back({"0", drive_and(w.drive, drive_not(ones)), s.zero});
    }
  }
  if (kind == Net_kind::pull0 || kind == Net_kind::pull1) {
    parts.push_back({kind == Net_kind::pull1 ? mask_text(bits) : std::string("0"), Drive::ones(bits), Level::pull});
  }
  std::erase_if(parts, [](const Part& p) { return p.d.none(); });
  std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.level > b.level; });

  // The weakest level decides alone when it is one writer that always drives: every other writer overrides it.
  std::optional<std::string> background;
  if (parts.size() > 1 && parts.back().d.full() && parts[parts.size() - 2].level != parts.back().level) {
    background = parts.back().v;
    parts.pop_back();
  }
  auto total = Drive::zero(bits);
  for (size_t i = 0; i < parts.size();) {
    const auto stronger = total;
    const auto free = i == 0 ? Drive::ones(bits) : drive_not(stronger);
    const auto level = parts[i].level;
    for (; i < parts.size() && parts[i].level == level; ++i) {
      total = drive_or(total, parts[i].d);
      parts[i].d = drive_and(parts[i].d, free);
    }
  }
  std::erase_if(parts, [](const Part& p) { return p.d.none(); });
  const auto gated = [&](const std::string& v, const Drive& d) {
    if (d.full()) {
      return v;
    }
    return v == "0" ? v : builder_.create_bit_and_stmts(v, drive_bits(d));
  };
  const auto any = [&](std::vector<std::string> terms) {
    std::erase(terms, "0");
    return terms.empty() ? std::string("0") : terms.size() == 1 ? terms.front() : builder_.create_bit_or_stmts(terms);
  };
  if (parts.empty()) {
    return background ? std::pair{*background, Drive::ones(bits)} : std::pair{unknown_text(bits), Drive::zero(bits)};
  }
  if (parts.size() == 1) {
    const auto& p = parts.front();
    if (!background || p.d.full()) {
      return {unknown_where_released(p.v, p.d), p.d};
    }
    if (p.d.kind == Drive::Kind::uniform) {
      return {emit_mux(booleanize(p.d.v), p.v, *background, bits, false), Drive::ones(bits)};
    }
    return {any({gated(p.v, p.d), gated(*background, drive_not(p.d))}), Drive::ones(bits)};
  }
  if (!background && parts.size() == 2 && complementary(parts[0].d, parts[1].d)) {
    return {emit_mux(booleanize(parts[0].d.v), parts[0].v, parts[1].v, bits, false), Drive::ones(bits)};
  }
  if (!background && parts.size() > 1 && std::all_of(parts.begin(), parts.end(), [&](const Part& p) {
        return p.level == parts.front().level && p.d.kind == Drive::Kind::uniform && p.d.enable != nullptr;
      })) {
    std::vector<Enable> enables;
    for (const auto& p : parts) {
      enables.push_back({p.d.enable, p.d.active_low});
    }
    if (const auto one = decoded(enables, [this](const slang::ast::Expression& e) { return try_eval_int(e); })) {
      const auto sel = to_pattern(lower_rvalue(*one->sel), one->bits, false);
      std::vector<std::string> values;
      for (const auto i : one->enables) {
        values.push_back(parts[i].v);
      }
      for (int bit = 0; bit < one->bits; ++bit) {
        const auto cond = booleanize(one->bits == 1 ? sel : extract_field(sel, bit, 1));
        for (size_t i = 0; i < values.size() / 2; ++i) {
          values[i] = emit_mux(cond, values[2 * i + 1], values[2 * i], bits, false);
        }
        values.resize(values.size() / 2);
      }
      return {values.front(), Drive::ones(bits)};
    }
  }
  std::vector<std::string> ones, zeros;
  for (const auto& p : parts) {
    ones.push_back(gated(p.v, p.d));
    zeros.push_back(gated(p.v == "0" ? mask_text(bits) : builder_.create_bit_not_stmts(p.v, bits), p.d));
  }
  std::string value;
  std::string unknown;  // the released and conflicting bits
  if (kind == Net_kind::wired_or) {
    value = any(ones);
  } else if (kind == Net_kind::wired_and) {
    value = builder_.create_bit_not_stmts(any(zeros), bits);
  } else {
    const auto h1 = any(ones), h0 = any(zeros);
    value = h1;
    if (background || total.full()) {
      unknown = builder_.create_bit_and_stmts(h1, h0);
    } else {
      unknown = builder_.create_bit_not_stmts(builder_.create_bit_xor_stmts(h1, h0), bits);
    }
    if (background) {
      value = any({value, gated(*background, drive_not(total))});
    }
  }
  if (unknown.empty() && !total.full()) {
    unknown = drive_bits(drive_not(total));
  }
  if (!unknown.empty()) {
    value = builder_.create_bit_xor_stmts(value, builder_.create_bit_and_stmts(unknown, unknown_text(bits)));
  }
  return {value, background ? Drive::ones(bits) : total};
}

// The writers of the bits [lo, lo + bits), cut to them.
std::vector<Piece> Slang_context::pieces_in(const std::vector<Piece>& pieces, int64_t lo, int bits) {
  std::vector<Piece> writers;
  for (const auto& p : pieces) {
    if (p.lo >= lo + bits || p.lo + p.width <= lo) {
      continue;
    }
    auto w = p;
    if (p.lo != lo || p.width != bits) {
      w.lo = lo;
      w.width = bits;
      w.value = extract_field(p.value, lo - p.lo, bits);
      w.drive = drive_slice(p.drive, lo - p.lo, bits);
    }
    writers.push_back(std::move(w));
  }
  return writers;
}

void Slang_context::resolve_release_nets() {
  if (rel_ == nullptr || rel_->empty()) {
    return;
  }
  std::vector<const ValueSymbol*> order;
  for (const auto& [sym, pieces] : net_pieces_) {
    order.push_back(sym);
  }
  std::sort(order.begin(), order.end(), sym_emit_less);
  for (const auto* sym : order) {
    const auto net = rel_->shared.at(sym);
    const auto pieces = net_pieces_.at(sym);  // copies: the builder calls below may rehash
    const auto ti = tinfo(sym->getType());
    std::vector<Lnast_builder::Concat_lane> lanes;
    std::vector<Drive> drives;
    set_pending_loc(pieces.empty() ? slang::SourceRange(sym->location, sym->location) : pieces.back().where);
    const auto pair = pair_ports_.find(sym);
    std::vector<Lnast_builder::Concat_lane> out_lanes;  // of an inout: what the module itself drives
    std::vector<Drive> out_drives;
    for (size_t c = 0; c + 1 < net.cuts.size(); ++c) {
      const auto lo = net.cuts[c];
      const auto bits = static_cast<int>(net.cuts[c + 1] - lo);
      auto writers = pieces_in(pieces, lo, bits);
      auto [value, drive] = resolve_writers(net.kind, bits, writers);
      if (pair != pair_ports_.end()) {
        std::erase_if(writers, [](const Piece& p) { return p.owner == Piece::outside; });
        auto [mine, driven] = resolve_writers(net.kind, bits, writers);
        out_lanes.push_back({mine, bits});
        out_drives.push_back(driven);
      }
      if (const auto it = packed_wire_bits_.find(sym); it != packed_wire_bits_.end()) {
        const auto leaves = it->second;
        for (int bit = 0; bit < bits; ++bit) {
          builder_.create_assign_stmts(leaves[static_cast<size_t>(lo + bit)], bits == 1 ? value : extract_field(value, bit, 1));
        }
      } else {
        lanes.push_back({value, bits});
      }
      drives.push_back(drive);
    }
    if (!lanes.empty()) {
      std::reverse(lanes.begin(), lanes.end());
      const auto whole = lanes.size() == 1 ? lanes.front().value : builder_.create_concat_stmts(lanes);
      builder_.create_assign_stmts(lname_of(*sym), ti.is_signed ? fit_wrap(whole, ti.bits, true) : whole);
    }
    if (is_tracked(*sym)) {
      builder_.create_assign_stmts(lname_of(drive_symbol(*sym)), drive_bits(drive_concat(drives)));
    }
    if (pair != pair_ports_.end()) {
      std::reverse(out_lanes.begin(), out_lanes.end());
      const auto whole = out_lanes.size() == 1 ? out_lanes.front().value : builder_.create_concat_stmts(out_lanes);
      builder_.create_assign_stmts(pair->second.out, ti.is_signed ? fit_wrap(whole, ti.bits, true) : whole);
      builder_.create_assign_stmts(pair->second.rest.drive, drive_bits(drive_concat(out_drives)));
    }
    resolve_others(*sym, net, pieces);
    clear_pending_loc();
  }
  // The drive of every other net: what its writers accumulated.
  order.clear();
  for (const auto& [comp, acc] : drive_acc_) {
    order.push_back(comp);
  }
  std::sort(order.begin(), order.end(), sym_emit_less);
  for (const auto* comp : order) {
    set_pending_loc(comp->location);
    builder_.create_assign_stmts(lname_of(*comp), drive_acc_.at(comp));
    clear_pending_loc();
  }
}

// ── reads that a released bit decides ───────────────────────────────────────

// Two runtime values where at least one can release. Plain: equal where both drive and released in the same places;
// casez and casex: equal where both drive.
std::string Slang_context::released_match(const std::string& lhs, const Tinfo& li, const Drive& l, const std::string& rhs, const Tinfo& ri, const Drive& r,
                                          Pattern_kind kind) {
  const auto differ = builder_.create_bit_xor_stmts(to_pattern(lhs, li.bits, li.is_signed), to_pattern(rhs, ri.bits, ri.is_signed));
  const auto both = drive_and(l, r);
  const auto same = mark_bool(builder_.create_eq_stmts(both.none() ? std::string("0") : builder_.create_bit_and_stmts(differ, drive_bits(both)), "0"));
  if (kind == Pattern_kind::casez || kind == Pattern_kind::casex) {
    return same;
  }
  return mark_bool(builder_.create_log_and_stmts(mark_bool(builder_.create_eq_stmts(drive_bits(l), drive_bits(r))), same));
}

std::optional<std::string> Slang_context::lower_released_equality(const slang::ast::BinaryExpression& expr, const std::string& lhs, const std::string& rhs) {
  if (rel_ == nullptr || !rel_->any_z) {
    return std::nullopt;
  }
  const auto l = lower_drive(expr.left());
  const auto r = lower_drive(expr.right());
  const auto cl = try_eval(expr.left()), cr = try_eval(expr.right());
  const bool lc = cl && cl->isInteger(), rc = cr && cr->isInteger();
  if ((lc && rc) || (l.full() && r.full())) {
    return std::nullopt;
  }
  const auto li = tinfo(*expr.left().type), ri = tinfo(*expr.right().type);
  std::string m;
  if (lc || rc) {
    if ((lc ? r : l).full()) {
      return std::nullopt;  // an ordinary value never matches an x or z digit
    }
    const auto& value = lc ? cl->integer() : cr->integer();
    const auto si = lc ? ri : li;
    m = match_pattern(lc ? rhs : lhs, si, bit_pattern(value, si.bits, Pattern_kind::plain, false), Pattern_kind::plain, drive_bits(lc ? r : l));
  } else {
    m = released_match(lhs, li, l, rhs, ri, r, Pattern_kind::plain);
  }
  return expr.op == slang::ast::BinaryOperator::CaseEquality ? m : mark_bool(builder_.create_log_not_stmts(m));
}

// A conversion to a two-state type: a released bit reads 0.
std::string Slang_context::two_state_value(const slang::ast::Expression& from, const slang::ast::Type& to, const std::string& v) {
  if (rel_ == nullptr || !rel_->any_z || to.isFourState() || !from.type->isFourState()) {
    return v;
  }
  const auto d = lower_drive(from);
  if (d.full()) {
    return v;
  }
  const auto ti = tinfo(*from.type);
  const auto driven = d.none() ? std::string("0") : builder_.create_bit_and_stmts(to_pattern(v, ti.bits, ti.is_signed), drive_bits(d));
  return ti.is_signed ? fit_wrap(driven, ti.bits, true) : driven;
}

// An input with a pull (`digits`: see Info::in_pull). A released bit reads the pull's value and counts as driven.
std::pair<std::string, Drive> Slang_context::pulled_value(const std::string& v, const Tinfo& ti, const Drive& d, std::string_view digits) {
  if (d.full()) {
    return {v, d};
  }
  const auto select = [&](std::string_view of) {
    if (digits.find_first_not_of(of) == std::string_view::npos) {
      return Drive::ones(ti.bits);
    }
    std::string mask = "0ub";
    for (const auto digit : digits) {
      mask += of.contains(digit) ? '1' : '0';
    }
    return digits.find_first_of(of) == std::string_view::npos ? Drive::zero(ti.bits) : mask_drive(ti.bits, std::move(mask));
  };
  const auto up = drive_and(select("1"), drive_not(d));
  const auto known = drive_or(d, select("01"));
  auto r = d.none() ? std::string("0") : builder_.create_bit_and_stmts(to_pattern(v, ti.bits, ti.is_signed), drive_bits(d));
  if (!up.none()) {
    r = r == "0" ? drive_bits(up) : builder_.create_bit_or_stmts({r, drive_bits(up)});
  }
  r = unknown_where_released(r, known);
  return {ti.is_signed ? fit_wrap(r, ti.bits, true) : r, drive_or(known, select("x"))};
}

// The pull on an input of an instance is one more writer of the net it is connected to.
void Slang_context::write_child_pull(const slang::ast::Expression& actual, std::string_view digits) {
  if (rel_ == nullptr) {
    return;
  }
  Release_scan::for_each_pull(
      actual, digits, [this](const slang::ast::Expression& e) { return try_eval_int(e); },
      [&](const ValueSymbol& net, int64_t lo, int64_t width, bool up) {
        if (rel_->shared.contains(&net)) {
          net_pieces_[&net].push_back({
              .lo = lo,
              .width = width,
              .value = up ? mask_text(static_cast<int>(width)) : std::string("0"),
              .drive = Drive::ones(static_cast<int>(width)),
              .strength = {.zero = Level::pull, .one = Level::pull},
              .where = actual.sourceRange,
              .owner = pair_owner_
          });
        }
      });
}

// ── bidirectional ports (compile.slang.inout_pair) ──────────────────────────

bool Slang_context::is_pair_port(const slang::ast::PortSymbol& port) const {
  if (!options_.inout_pair || port.direction != slang::ast::ArgumentDirection::InOut || port.internalSymbol == nullptr) {
    return false;
  }
  const auto* body = enclosing_body(port);
  return body != nullptr && !Release_scan::is_stub(sm_, *body);  // what a cell without a body drives is not known
}

bool Slang_context::reads_input_pin(const Info& child, const slang::ast::PortSymbol& port, const slang::ast::Expression& target) {
  const auto pair = child.pairs.find(port.name);
  const auto* base = lhs_base_symbol(target);
  const auto* body = base != nullptr ? enclosing_body(*base) : nullptr;
  if (pair == child.pairs.end() || pair->second.driven || body == nullptr) {
    return false;
  }
  const auto ports = body->getPortList();
  return std::any_of(ports.begin(), ports.end(), [&](const auto* p) {
    const auto* in = p->template as_if<slang::ast::PortSymbol>();
    return in != nullptr && in->internalSymbol == base && in->direction == slang::ast::ArgumentDirection::In;
  });
}

// `inout p`: the output p with its drive, and the input p__in with its own. Inside, p is a net that both write.
void Slang_context::emit_inout_pair(const slang::ast::PortSymbol& port, const Lnast_nid& in_tup, const Lnast_nid& out_tup) {
  const auto it = rel_->pairs.find(port.name);
  if (it == rel_->pairs.end()) {
    return;  // refused
  }
  const auto& sym = port.internalSymbol->as<ValueSymbol>();
  const auto ti = tinfo(sym.getType());
  const auto& raw = it->second;
  Pair_refs refs = {
      .out = ref_name_of_raw(port.name),
      .rest
      = {.drive = ref_name_of_raw(raw.drive), .in = ref_name_of_raw(raw.in), .in_drive = raw.in_drive.empty() ? std::string{} : ref_name_of_raw(raw.in_drive)}
  };
  auto& ln = *builder_.lnast;
  const auto add = [&](const std::string& raw_name, const std::string& name, bool is_out, bool is_signed) {
    used_names_.insert(raw_name);
    ln.set_pending_srcid(mint_loc(port.location));
    auto entry = ln.add_child(is_out ? out_tup : in_tup, Lnast_ntype::create_store());
    ln.add_child(entry, Lnast_node::create_ref(name));
    ln.add_child(entry, Lnast_node::create_const("nil"));
    emit_prim_type_int(entry, ti.bits, is_signed);
    if (is_out) {
      auto st = ln.add_child(entry, Lnast_ntype::create_stages());
      ln.add_child(st, Lnast_node::create_const("nil"));
      ln.add_child(st, Lnast_node::create_const("nil"));
    }
    return entry;
  };
  const auto out = add(std::string(port.name), refs.out, true, ti.is_signed);
  ln.add_port_attr(out, refs.out, "drive", refs.rest.drive);
  ln.add_port_attr(out, refs.out, "pad", refs.rest.in);
  add(raw.drive, refs.rest.drive, true, false);
  const auto in = add(raw.in, refs.rest.in, false, ti.is_signed);
  if (!raw.in_drive.empty()) {
    ln.add_port_attr(in, refs.rest.in, "drive", refs.rest.in_drive);
    add(raw.in_drive, refs.rest.in_drive, false, false);
  }
  ln.set_pending_srcid(hhds::SourceId_invalid);
  sym_lname_[&sym] = suffixed_ref_of(refs.out, "__net");
  pair_ports_.emplace(&sym, std::move(refs));
}

// What the instance connected to `target` through an inout reads: every other writer of those bits, which
// resolve_others computes once all of them are known.
void Slang_context::read_others(const slang::ast::Expression& target, int owner, std::string& value, Drive& drive) {
  std::vector<Lnast_builder::Concat_lane> lanes;  // least significant first
  std::vector<Drive> drives;
  const bool followed = for_each_target(
      target, 0, [](const slang::ast::Type& t) { return tinfo(t).bits; },
      [&](const slang::ast::Expression& part, int64_t lo) {
        const auto* sym = lhs_base_symbol(part);
        const auto bits = tinfo(*part.type).bits;
        if (sym == nullptr || !rel_->shared.contains(sym)) {
          std::string v;
          Drive d;
          lower_released(part, v, d);
          lanes.push_back({v, bits});
          drives.push_back(d);
          return;
        }
        const auto r = Release_scan::range_of(part, [this](const slang::ast::Expression& x) { return try_eval_int(x); });
        if (!r.exact) {
          return;  // write_structural reports it
        }
        Others o{.lo = r.lo, .width = r.width, .owner = owner, .owner_lo = lo};
        o.value = suffixed_ref_of(lname_of(*sym), "__others");
        o.drive = suffixed_ref_of(o.value, "__drive");
        for (const auto* name : {&o.value, &o.drive}) {
          builder_.create_declare_stmts(*name, "wire", int_max_str(bits, false), int_min_str(bits, false));
        }
        lanes.push_back({o.value, bits});
        drives.push_back(mask_drive(bits, o.drive));
        net_others_[sym].push_back(std::move(o));
      });
  if (!followed || lanes.empty()) {
    return;
  }
  std::reverse(lanes.begin(), lanes.end());
  value = lanes.size() == 1 ? lanes.front().value : builder_.create_concat_stmts(lanes);
  drive = drive_concat(drives);
}

void Slang_context::resolve_others(const ValueSymbol& sym, const Shared_net& net, const std::vector<Piece>& pieces) {
  const auto it = net_others_.find(&sym);
  if (it == net_others_.end()) {
    return;
  }
  for (const auto& o : std::vector<Others>(it->second)) {
    std::vector<Lnast_builder::Concat_lane> lanes;
    std::vector<Drive> drives;
    for (size_t c = 0; c + 1 < net.cuts.size(); ++c) {
      const auto lo = std::max(net.cuts[c], o.lo);
      const auto bits = static_cast<int>(std::min(net.cuts[c + 1], o.lo + o.width) - lo);
      if (bits <= 0) {
        continue;
      }
      auto writers = pieces_in(pieces, lo, bits);
      auto own = Drive::zero(bits);
      const auto is_own = [&](const Piece& p) { return p.owner == o.owner && p.owner_lo == o.owner_lo; };
      for (const auto& p : writers) {
        if (is_own(p)) {
          own = drive_or(own, p.drive);
        }
      }
      std::erase_if(writers, is_own);
      auto [value, drive] = resolve_writers(net.kind, bits, writers);
      // A pull, a weak writer or the pin of the top module only counts while the instance does not drive.
      auto strong = Drive::zero(bits);
      bool weaker = net.kind == Net_kind::pull0 || net.kind == Net_kind::pull1;
      for (const auto& p : writers) {
        const auto s = p.strength;
        weaker |= (s.zero != Level::highz && s.zero < Level::strong) || (s.one != Level::highz && s.one < Level::strong);
        if (s.zero >= Level::strong && s.one >= Level::strong) {
          strong = drive_or(strong, p.drive);
        } else if (s.one >= Level::strong) {
          strong = drive_or(strong, drive_and(p.drive, mask_drive(bits, p.value)));
        } else if (s.zero >= Level::strong) {
          strong = drive_or(strong, drive_and(p.drive, drive_not(mask_drive(bits, p.value))));
        }
      }
      if (weaker) {
        drive = drive_or(strong, drive_and(drive, drive_not(own)));
      }
      lanes.push_back({value, bits});
      drives.push_back(drive);
    }
    std::reverse(lanes.begin(), lanes.end());
    builder_.create_assign_stmts(o.value, lanes.size() == 1 ? lanes.front().value : builder_.create_concat_stmts(lanes));
    builder_.create_assign_stmts(o.drive, drive_bits(drive_concat(drives)));
  }
}
