// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Module / process / instance lowering. Two-phase
// like CIRCT Structure.cpp: each module body is collected (state-variable
// classification seeded from always-block timing patterns, the yosys-slang
// async_pattern.cc model) before its members lower in source order. Every
// module emits one Lnast in the extracted unit form; instances lower to
// func_call statements the upass/tolg Sub machinery resolves by module name.

#include <algorithm>
#include <cctype>
#include <charconv>
#include <functional>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "bus_name.hpp"
#include "debug_env.hpp"
#include "dlop.hpp"
#include "hlop/memory_init.hpp"
#include "pyrope_ident.hpp"
#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Lookup.h"
#include "slang/ast/Statement.h"
#include "slang/ast/TimingControl.h"
#include "slang/ast/expressions/AssertionExpr.h"
#include "slang/ast/symbols/AttributeSymbol.h"
#include "slang/ast/symbols/CompilationUnitSymbols.h"
#include "slang/ast/symbols/ParameterSymbols.h"
#include "slang/ast/types/AllTypes.h"
#include "slang/syntax/AllSyntax.h"
#include "slang/syntax/SyntaxTree.h"
#include "slang_context.hpp"
#include "str_tools.hpp"

using slang::ast::ExpressionKind;
using slang::ast::StatementKind;
using slang::ast::SymbolKind;

namespace {

// A STABLE TOTAL ORDER over AST symbols — for every place this reader has to
// linearize a pointer-keyed container before appending IR.
//
// `(location, name)` is NOT a total order. A generate-loop body is elaborated
// once per index, so every replica of a symbol declared INSIDE it shares both
// keys: the comparator then reports each pair equivalent and `std::sort` keeps
// whatever order the `flat_hash_set` handed it, which abseil perturbs by the
// table's heap address. That leaked straight into the output. Two back-to-back
// `--emit-dir pyrope:` runs over minion produced 22 DIFFERING files, and
// because `lname_of`'s `_sN` uniquing numbers names in first-reference order,
// the differences were not only statement order but SIGNAL IDENTITY:
// `intpipe_csr_msgs` came out pairing `oob_mem` with `oob_wr_ptr_s6` in one run
// and with `_s7` in the next. A checked-in Pyrope tree cannot be LEC'd against
// a freshly compiled Verilog reference under that: the two sides' state names
// permute and the miter compares the wrong replicas (the `nxt:oob_rd_ptr_sN`
// counterexamples that moved from run to run).
//
// The hierarchical path (`…gen_msg_ptrs_port[1].oob_rd_ptr`) is unique per
// ELABORATED symbol and identical across runs, so it separates exactly the
// symbols that tie. It is built only on a tie, so the common case pays nothing.
namespace {
// The SourceManager of the compile being lowered (Slang_context::set_source_manager). A SourceLocation orders by
// slang's BUFFER id, and buffer ids follow the order files finished loading -- slang loads in parallel, so it varies
// from run to run: symbols from two files (vortex's interface definitions) sorted differently, the LNAST statement
// order and temporary numbering moved, and the compiled graphs' bytes changed between identical runs (a warm
// `lhd synth` then missed its completed placement). Compare by original file name and offset instead.
thread_local const slang::SourceManager* tls_emit_sm = nullptr;
}  // namespace

}  // namespace

bool sym_emit_less(const slang::ast::Symbol* a, const slang::ast::Symbol* b) {
  if (a == b) {
    return false;
  }
  if (a->location != b->location) {
    if (tls_emit_sm != nullptr && a->location.buffer() != b->location.buffer()) {
      const auto la = tls_emit_sm->getFullyOriginalLoc(a->location);
      const auto lb = tls_emit_sm->getFullyOriginalLoc(b->location);
      if (la.valid() && lb.valid()) {
        const auto fa = tls_emit_sm->getFileName(la), fb = tls_emit_sm->getFileName(lb);
        if (fa != fb) {
          return fa < fb;
        }
        if (la.offset() != lb.offset()) {
          return la.offset() < lb.offset();
        }
      }
    }
    if (a->location.buffer() == b->location.buffer()) {
      return a->location < b->location;
    }
  }
  if (a->name != b->name) {
    return a->name < b->name;
  }
  return a->getHierarchicalPath() < b->getHierarchicalPath();
}

namespace {

// Sorted (sym_emit_less) copy of a pointer-keyed container — the KEYS for a
// map, the elements for a set. Every loop in this reader that iterates a
// `flat_hash_set`/`flat_hash_map` of AST symbols to APPEND IR has to go through
// this: abseil's iteration order varies with the table's heap address, and the
// name uniquing downstream turns that into differing output (see sym_emit_less).
// One helper rather than the copy/sort spelled out at each site, so the next
// container that needs linearizing cannot get a subtly different version.
template <class C>
auto emit_ordered(const C& c) {
  using Elem = std::remove_cvref_t<decltype(*c.begin())>;
  if constexpr (requires(const Elem& e) { e.first; }) {
    std::vector<std::remove_cvref_t<decltype(c.begin()->first)>> v;
    v.reserve(c.size());
    for (const auto& e : c) {
      v.push_back(e.first);
    }
    std::sort(v.begin(), v.end(), sym_emit_less);
    return v;
  } else {
    std::vector<Elem> v(c.begin(), c.end());
    std::sort(v.begin(), v.end(), sym_emit_less);
    return v;
  }
}

// True iff `type` bottoms out in plain bits with no STRUCT anywhere in its
// shape (recurses through any number of packed/unpacked array dimensions).
// Used to gate the per-field leaf-wire bundle split: a field that is a plain
// multi-dimensional array (e.g. CIRCT's `logic [1:0][5:0] enq`) is fine — its
// whole value is just `getBitWidth()` flat bits, same as a scalar field — but
// a (possibly array-of-) nested struct field needs its own recursive split,
// which the bundle path does not do (see is_scalar_struct_var).
bool field_type_is_struct_free(const slang::ast::Type& type) {
  const auto& ct = type.getCanonicalType();
  // A packed UNION counts like a struct: a deep write `x.u.member = v` needs
  // the flat whole-struct net to root its RMW exactly as a nested struct does
  // (rooting on the detupled base wrote an undeclared flat net nobody reads).
  if (ct.isStruct() || ct.isPackedUnion()) {
    return false;
  }
  if (ct.isPackedArray() || ct.isUnpackedArray()) {
    return field_type_is_struct_free(*ct.getArrayElementType());
  }
  return true;
}

// True iff a field of this type CANNOT be represented as an independent bundle
// leaf without breaking the deep-access routing. A plain (non-array) nested
// packed struct is fine: a deep read `io.sub.x` lowers as a MemberAccess whose
// base `io.sub` routes through the leaf net (read_leaf), and a whole-copy /
// whole-read reassembles the leaf as flat bits — so `sub` gets its own leaf and
// the false self-loop is broken (small_todo_working.md Type B). But ANY ARRAY
// dimension over a non-struct-free element forces the flat bus: a deep access
// `io.arr[i]` lowers as an ElementSelect on the leaf, which does not route back
// to the leaf net (it needs the whole-struct bus + element bit-offset), so the
// struct must stay flat. Recurses so a nested struct that itself holds an
// array-of-struct field also forces the flat bus.
bool field_forces_flat_bus(const slang::ast::Type& type) {
  const auto& ct = type.getCanonicalType();
  if (ct.isPackedArray() || ct.isUnpackedArray()) {
    return !field_type_is_struct_free(type);  // array-of-struct (or struct-through-array)
  }
  if (ct.isStruct()) {
    for (const auto& f : ct.as<slang::ast::PackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
      if (field_forces_flat_bus(f.getType())) {
        return true;
      }
    }
    return false;  // nested struct whose sub-fields are all bundle-safe
  }
  return false;  // plain bits
}

// (`lhs_base_symbol` — the assignment-target spine walk — lives in
// slang_context.hpp: slang_expr.cpp needs it too, as the cheap pre-test in
// front of `resolve_packed_lvalue`.)

}  // namespace

// The real expression of an unknown-module (UninstantiatedDef) port
// connection. slang binds these against the ERROR type (there is no port to
// type them), wrapping the bound expression in an InvalidExpression — unwrap
// to the self-determined child. Returns nullptr for an unconnected `.p()`
// (EmptyArgument) or a non-simple (assertion-shaped) connection.
const slang::ast::Expression* unknown_conn_expr(const slang::ast::AssertionExpr* conn) {
  if (conn == nullptr) {
    return nullptr;
  }
  const auto* sae = conn->as_if<slang::ast::SimpleAssertionExpr>();
  if (sae == nullptr) {
    return nullptr;
  }
  const auto* e = &sae->expr;
  while (e != nullptr && e->kind == ExpressionKind::Invalid) {
    e = e->as<slang::ast::InvalidExpression>().child;
  }
  if (e == nullptr || e->kind == ExpressionKind::EmptyArgument) {
    return nullptr;
  }
  return e;
}

namespace {

// Collect the symbols written by a statement subtree, split by style.
struct Write_collector : public slang::ast::ASTVisitor<Write_collector, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_set<const slang::ast::ValueSymbol*> blocking;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> nonblocking;
  // Optional: "is this `if` already decided at elaboration time?" When set, a
  // decided conditional contributes only its LIVE arm's writes -- a dead arm
  // never executes, so counting its writes invents state. That is how the loop
  // counter of a `for` inside `if (STEP != 0)` (STEP == 0) became an undriven
  // latch once lower_conditional correctly stopped lowering the arm.
  // Left EMPTY by the other consumers, which keep the see-everything behavior.
  std::function<std::optional<bool>(const slang::ast::ConditionalStatement&)> decided;
  std::function<std::optional<const slang::ast::Statement*>(const slang::ast::CaseStatement&)> decided_case;

  std::vector<const slang::ast::ImmediateAssertionStatement*>* assertions = nullptr;
  void handle(const slang::ast::ImmediateAssertionStatement& stmt) {
    if (assertions && !stmt.isDeferred && stmt.assertionKind == slang::ast::AssertionKind::Assert) {
      assertions->push_back(&stmt);
    }
    visitDefault(stmt);
  }

  bool skip_loop_controls = false;
  // The counters that are only compile-time values. Others are kept: the header of their loop writes them.
  const absl::flat_hash_set<const slang::ast::Symbol*>* private_counters = nullptr;
  void handle(const slang::ast::ForLoopStatement& s) {
    if (skip_loop_controls) {
      for (const auto* init : private_counters != nullptr && s.loopVars.empty() ? s.initializers : std::span<const slang::ast::Expression* const>{}) {
        const auto* assign = init->as_if<slang::ast::AssignmentExpression>();
        const auto* sym = assign != nullptr ? lhs_base_symbol(assign->left()) : nullptr;
        if (sym != nullptr && !private_counters->contains(sym)) {
          blocking.insert(sym);
        }
      }
      s.body.visit(*this);
    } else {
      visitDefault(s);
    }
  }

  void handle(const slang::ast::ConditionalStatement& s) {
    if (decided) {
      if (const auto k = decided(s); k.has_value()) {
        if (*k) {
          s.ifTrue.visit(*this);
        } else if (s.ifFalse != nullptr) {
          s.ifFalse->visit(*this);
        }
        return;  // the dead arm's writes never happen
      }
    }
    visitDefault(s);
  }

  void handle(const slang::ast::CaseStatement& s) {
    if (const auto arm = decided_case ? decided_case(s) : std::nullopt) {
      if (*arm != nullptr) {
        (*arm)->visit(*this);
      }
      return;
    }
    visitDefault(s);
  }

  void handle(const slang::ast::UnaryExpression& expr) {
    using slang::ast::UnaryOperator;
    if (expr.op == UnaryOperator::Preincrement || expr.op == UnaryOperator::Postincrement || expr.op == UnaryOperator::Predecrement
        || expr.op == UnaryOperator::Postdecrement) {
      if (const auto* sym = lhs_base_symbol(expr.operand())) {
        blocking.insert(sym);
      }
    }
    visitDefault(expr);
  }

  void handle(const slang::ast::AssignmentExpression& expr) {
    auto& set = expr.isNonBlocking() ? nonblocking : blocking;

    std::function<void(const slang::ast::Expression&)> note = [&](const slang::ast::Expression& lhs) {
      if (lhs.kind == ExpressionKind::Concatenation) {
        for (const auto* op : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
          note(*op);
        }
        return;
      }
      if (lhs.kind == ExpressionKind::SimpleAssignmentPattern) {
        for (const auto* op : lhs.as<slang::ast::SimpleAssignmentPatternExpression>().elements()) {
          note(slang_release::output_target(*op));
        }
        return;
      }
      if (const auto* sym = lhs_base_symbol(lhs)) {
        set.insert(sym);
      }
    };
    note(expr.left());

    if (expr.left().kind == ExpressionKind::SimpleAssignmentPattern) {
      expr.right().visit(*this);  // the elements are wrapped in assignments of their own
    } else {
      visitDefault(expr);
    }
  }
};

// A module-scope integer used exclusively inside the for loops that bind it
// is an elaboration control, even when those loops sit under a runtime enable.
// Record outside uses before/after each loop (including uses in other processes)
// and body writes, so an observable retained counter still gets state analysis.
struct Loop_control_usage : public slang::ast::ASTVisitor<Loop_control_usage, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_set<const slang::ast::ValueSymbol*> counters;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> observed;
  absl::flat_hash_map<const slang::ast::ValueSymbol*, unsigned> active;
  bool in_header = false;

  void handle(const slang::ast::ForLoopStatement& loop) {
    std::vector<const slang::ast::ValueSymbol*> bound;
    for (const auto* var : loop.loopVars) {
      bound.push_back(var);
    }
    for (const auto* init : loop.initializers) {
      if (init->kind != ExpressionKind::Assignment) {
        continue;
      }
      const auto& lhs = init->as<slang::ast::AssignmentExpression>().left();
      if (lhs.kind == ExpressionKind::NamedValue) {
        bound.push_back(&lhs.as<slang::ast::NamedValueExpression>().symbol);
      }
    }
    for (const auto* var : bound) {
      counters.insert(var);
      if (active[var]++ != 0) {
        observed.insert(var);  // nested reuse is not a private control
      }
    }
    const bool saved_header = in_header;
    in_header = true;
    for (const auto* var : loop.loopVars) {
      if (const auto* init = var->getInitializer()) {
        init->visit(*this);
      }
    }
    for (const auto* init : loop.initializers) {
      init->visit(*this);
    }
    if (loop.stopExpr) {
      loop.stopExpr->visit(*this);
    }
    for (const auto* step : loop.steps) {
      step->visit(*this);
    }
    in_header = false;
    loop.body.visit(*this);
    in_header = saved_header;
    for (const auto* var : bound) {
      --active[var];
    }
  }

  void handle(const slang::ast::ValueExpressionBase& expr) {
    if (auto it = active.find(&expr.symbol); it == active.end() || it->second == 0) {
      observed.insert(&expr.symbol);
    }
  }

  void handle(const slang::ast::AssignmentExpression& expr) {
    if (!in_header) {
      Write_collector writes;
      expr.visit(writes);
      observed.insert(writes.blocking.begin(), writes.blocking.end());
      observed.insert(writes.nonblocking.begin(), writes.nonblocking.end());
    }
    visitDefault(expr);
  }

  void handle(const slang::ast::UnaryExpression& expr) {
    using slang::ast::UnaryOperator;
    if (!in_header
        && (expr.op == UnaryOperator::Preincrement || expr.op == UnaryOperator::Postincrement || expr.op == UnaryOperator::Predecrement
            || expr.op == UnaryOperator::Postdecrement)) {
      if (const auto* sym = lhs_base_symbol(expr.operand())) {
        observed.insert(sym);
      }
    }
    visitDefault(expr);
  }
};

// Symbols a statement subtree READS: rvalues, conditions and the selector
// indices of an lvalue (`q[i] <= d` reads `i`, not `q`).
struct Read_collector : public slang::ast::ASTVisitor<Read_collector, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_set<const slang::ast::ValueSymbol*> reads;

  void lhs_selectors(const slang::ast::Expression& e) {
    switch (e.kind) {
      case ExpressionKind::Conversion  : lhs_selectors(e.as<slang::ast::ConversionExpression>().operand()); return;
      case ExpressionKind::MemberAccess: lhs_selectors(e.as<slang::ast::MemberAccessExpression>().value()); return;
      case ExpressionKind::Concatenation:
        for (const auto* op : e.as<slang::ast::ConcatenationExpression>().operands()) {
          lhs_selectors(*op);
        }
        return;
      case ExpressionKind::ElementSelect: {
        const auto& es = e.as<slang::ast::ElementSelectExpression>();
        es.selector().visit(*this);
        lhs_selectors(es.value());
        return;
      }
      case ExpressionKind::RangeSelect: {
        const auto& rs = e.as<slang::ast::RangeSelectExpression>();
        rs.left().visit(*this);
        rs.right().visit(*this);
        lhs_selectors(rs.value());
        return;
      }
      default: return;
    }
  }
  void handle(const slang::ast::AssignmentExpression& expr) {
    lhs_selectors(expr.left());
    expr.right().visit(*this);
  }
  void handle(const slang::ast::ValueExpressionBase& expr) { reads.insert(&interface_signal(expr.symbol)); }
};

// Symbols DEFINITELY assigned (blocking) on EVERY path through `stmt`.
//
// This is what decides an INFERRED LATCH: in a level-sensitive process, a
// variable that some path leaves unwritten RETAINS ITS VALUE, which is a latch —
// `always @(*) if (en) q = d;` is the canonical form, and every synthesis tool
// infers a `$dlatch` from it. Without this analysis the reader classified such a
// block as pure combinational logic and emitted `q = en ? d : X`, dropping the
// hold path entirely: measured on inou/prp/tests/equiv/latch_enable_hold.v,
// whose round-trip came back as a stateless `comb`.
//
// BIASED TOWARD COMBINATIONAL on anything not precisely modelled. The two errors
// are not symmetric: calling comb logic a latch INSERTS state that the source
// never had (a new, silent miscompile), while missing a latch reproduces today's
// behaviour. So an unhandled statement kind reports every write beneath it as
// definite, and only the shapes below — an `if` with no `else`, a `case` with no
// `default` — actually produce a latch.
//
// `strict` INVERTS that bias for a caller that needs a proof rather than a
// guess: an unmodelled statement kind then reports NOTHING. The wire promotion
// in lower_members is such a caller — there an over-report turns a
// CONDITIONALLY stored net into a single-driver `wire`, the wrong direction.
// `for (int i…) if (sel==i) s = …;` is the shape that separates the two modes:
// the loop hits the `default` arm below, so the permissive mode calls that one
// store definite even though `sel` may match no iteration and `s` then holds.
// Neither mode models a `disable`-escape, the only control transfer that can
// skip a write inside a modelled shape (`break`/`continue` need a loop, which is
// unmodelled anyway, and `return` needs a function body, never descended into).
void definite_blocking_writes(const slang::ast::Statement& stmt, absl::flat_hash_set<const slang::ast::ValueSymbol*>& out,
                              const std::function<bool(const slang::ast::CaseStatement&)>& exhaustive, bool strict = false, bool nonblocking = false,
                              bool whole_only = false) {
  using slang::ast::StatementKind;
  auto all_writes_below = [&](const slang::ast::Statement& s) {
    if (whole_only) {
      return;  // an unmodelled statement kind proves no whole-symbol write
    }
    Write_collector wc;
    s.visit(wc);
    const auto& writes = nonblocking ? wc.nonblocking : wc.blocking;
    out.insert(writes.begin(), writes.end());
  };
  auto intersect_into = [&](const std::vector<const slang::ast::Statement*>& arms) {
    if (arms.empty()) {
      return;
    }
    absl::flat_hash_set<const slang::ast::ValueSymbol*> acc;
    definite_blocking_writes(*arms.front(), acc, exhaustive, strict, nonblocking, whole_only);
    for (size_t i = 1; i < arms.size(); ++i) {
      absl::flat_hash_set<const slang::ast::ValueSymbol*> other;
      definite_blocking_writes(*arms[i], other, exhaustive, strict, nonblocking, whole_only);
      absl::flat_hash_set<const slang::ast::ValueSymbol*> keep;
      for (const auto* sym : acc) {
        if (other.contains(sym)) {
          keep.insert(sym);
        }
      }
      acc = std::move(keep);
    }
    out.insert(acc.begin(), acc.end());
  };

  switch (stmt.kind) {
    case StatementKind::Empty: return;
    case StatementKind::List:
      for (const auto* s : stmt.as<slang::ast::StatementList>().list) {
        definite_blocking_writes(*s, out, exhaustive, strict, nonblocking, whole_only);  // sequential: a later write still counts
      }
      return;
    case StatementKind::Block: definite_blocking_writes(stmt.as<slang::ast::BlockStatement>().body, out, exhaustive, strict, nonblocking, whole_only); return;
    case StatementKind::Timed: definite_blocking_writes(stmt.as<slang::ast::TimedStatement>().stmt, out, exhaustive, strict, nonblocking, whole_only); return;
    case StatementKind::ExpressionStatement: {
      const auto& e = stmt.as<slang::ast::ExpressionStatement>().expr;
      if (e.kind == ExpressionKind::Call && !nonblocking) {
        // A task/function call copies every output/inout argument out on return: a
        // blocking write of each actual on this path (e.g. a DPI task's outputs).
        for (const auto* arg : e.as<slang::ast::CallExpression>().arguments()) {
          if (arg == nullptr || arg->kind != ExpressionKind::Assignment) {
            continue;
          }
          const slang::ast::Expression* bare = &arg->as<slang::ast::AssignmentExpression>().left();
          while (bare->kind == ExpressionKind::Conversion) {
            bare = &bare->as<slang::ast::ConversionExpression>().operand();
          }
          if (whole_only && bare->kind != ExpressionKind::NamedValue) {
            continue;
          }
          if (const auto* sym = lhs_base_symbol(*bare)) {
            out.insert(sym);
          }
        }
        return;
      }
      if (e.kind != ExpressionKind::Assignment) {
        return;
      }
      const auto& a = e.as<slang::ast::AssignmentExpression>();
      if (!nonblocking && !a.isCompound() && !a.isNonBlocking()) {
        const auto whole = [](const slang::ast::Expression* v) {
          while (v->kind == ExpressionKind::Conversion && v->type->getBitWidth() == v->as<slang::ast::ConversionExpression>().operand().type->getBitWidth()) {
            v = &v->as<slang::ast::ConversionExpression>().operand();
          }
          return v->kind == ExpressionKind::NamedValue ? &v->as<slang::ast::NamedValueExpression>().symbol : nullptr;
        };
        if (const auto* sym = whole(&a.left()); sym != nullptr && sym == whole(&a.right())) {
          return;  // `x = x;` holds
        }
      }
      if (a.isNonBlocking() != nonblocking) {
        return;  // a `<=` in a level-sensitive block is the M1 latch idiom unless collect_state_vars proves it logic
      }
      std::function<void(const slang::ast::Expression&)> note = [&](const slang::ast::Expression& lhs) {
        if (lhs.kind == ExpressionKind::Concatenation) {
          for (const auto* op : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
            note(*op);
          }
          return;
        }
        // `whole_only` counts a write only when it covers the whole symbol (`q <= d`, not `q[0] <= d`).
        const slang::ast::Expression* bare = &lhs;
        while (bare->kind == ExpressionKind::Conversion) {
          bare = &bare->as<slang::ast::ConversionExpression>().operand();
        }
        if (whole_only && bare->kind != ExpressionKind::NamedValue) {
          return;
        }
        if (const auto* sym = lhs_base_symbol(lhs)) {
          out.insert(sym);
        }
      };
      note(a.left());
      return;
    }
    case StatementKind::Conditional: {
      const auto& c = stmt.as<slang::ast::ConditionalStatement>();
      if (c.ifFalse == nullptr) {
        return;  // THE latch shape: the un-taken path holds the previous value
      }
      intersect_into({&c.ifTrue, c.ifFalse});
      return;
    }
    case StatementKind::Case: {
      const auto& c = stmt.as<slang::ast::CaseStatement>();
      if (c.defaultCase == nullptr && !exhaustive(c)) {
        // No default => an unmatched selector holds. A `unique`/`priority`
        // qualifier is a CLAIM about the selector, not a proof of coverage, so it
        // is deliberately not treated as one here.
        return;
      }
      std::vector<const slang::ast::Statement*> arms;
      if (c.defaultCase) {
        arms.push_back(c.defaultCase);
      }
      for (const auto& item : c.items) {
        arms.push_back(item.stmt);
      }
      intersect_into(arms);
      return;
    }
    default:
      if (strict) {
        return;  // no proof this runs at all (a loop may iterate zero times)
      }
      all_writes_below(stmt);
      return;  // bias to combinational (see above)
  }
}

// Slang's speculative evaluator declines functions with static locals because
// those locals can retain state between calls. Constant-function evaluation is
// safe for a ROM initializer only if every local it reads was assigned during
// this invocation. Check nested callees under the same rule.
using Function_cache = absl::flat_hash_map<const slang::ast::SubroutineSymbol*, bool>;
using Written_locals = absl::flat_hash_set<const slang::ast::ValueSymbol*>;

bool stateless_initializer_function(const slang::ast::SubroutineSymbol& sub, Function_cache& cache);

struct Initializer_reads : slang::ast::ASTVisitor<Initializer_reads, slang::ast::VisitFlags::AllGood> {
  const Written_locals& written;
  Function_cache& cache;
  slang::ast::EvalContext* caller;
  bool valid = true;
  Initializer_reads(const Written_locals& written_locals, Function_cache& function_cache, slang::ast::EvalContext* caller_context = nullptr)
      : written(written_locals), cache(function_cache), caller(caller_context) {}

  void handle(const slang::ast::ValueExpressionBase& value) {
    valid &= written.contains(&value.symbol) || value.symbol.kind == SymbolKind::Parameter || value.symbol.kind == SymbolKind::EnumValue
             || (caller && caller->findLocal(&value.symbol));
  }
  void handle(const slang::ast::CallExpression& call) {
    if (call.isSystemCall() || call.thisClass() || !stateless_initializer_function(*std::get<const slang::ast::SubroutineSymbol*>(call.subroutine), cache)) {
      valid = false;
      return;
    }
    visitDefault(call);
  }
  void handle(const slang::ast::AssignmentExpression&) { valid = false; }
  void handle(const slang::ast::UnaryExpression& expr) {
    using slang::ast::UnaryOperator;
    if (expr.op == UnaryOperator::Preincrement || expr.op == UnaryOperator::Postincrement || expr.op == UnaryOperator::Predecrement
        || expr.op == UnaryOperator::Postdecrement) {
      valid = false;
    } else {
      visitDefault(expr);
    }
  }
};

bool stateless_initializer_function(const slang::ast::SubroutineSymbol& sub, Function_cache& cache) {
  if (auto [it, fresh] = cache.try_emplace(&sub, false); !fresh) {
    return it->second;  // Also stops recursion.
  }
  if (!sub.returnValVar || sub.flags.has(slang::ast::MethodFlags::DPIImport)) {
    return false;
  }
  Written_locals known;
  for (auto arg : sub.getArguments()) {
    if (arg->direction != slang::ast::ArgumentDirection::In) {
      return false;
    }
    known.insert(arg);
  }
  using namespace slang::ast;
  const auto check = [&](auto&& self, const Statement& stmt, Written_locals& written) -> bool {
    const auto readable = [&](const Expression& expr) {
      Initializer_reads reads(written, cache);
      expr.visit(reads);
      return reads.valid;
    };
    switch (stmt.kind) {
      case StatementKind::Empty: return true;
      case StatementKind::VariableDeclaration: return !stmt.as<VariableDeclStatement>().symbol.getInitializer();
      case StatementKind::Block: {
        const auto& block = stmt.as<BlockStatement>();
        return block.blockKind == StatementBlockKind::Sequential && self(self, block.body, written);
      }
      case StatementKind::List:
        for (auto child : stmt.as<StatementList>().list) {
          if (!self(self, *child, written)) {
            return false;
          }
        }
        return true;
      case StatementKind::ExpressionStatement: {
        auto* a = stmt.as<ExpressionStatement>().expr.as_if<AssignmentExpression>();
        if (!a || a->isCompound() || a->isNonBlocking() || a->left().kind != ExpressionKind::NamedValue || !readable(a->right())) {
          return false;
        }
        const auto& dest = a->left().as<NamedValueExpression>().symbol;
        if (dest.getParentScope() != &sub) {
          return false;
        }
        written.insert(&dest);
        return true;
      }
      case StatementKind::Conditional: {
        const auto& branch = stmt.as<ConditionalStatement>();
        for (const auto& cond : branch.conditions) {
          if (cond.pattern || !readable(*cond.expr)) {
            return false;
          }
        }
        auto left = written, right = written;
        if (!self(self, branch.ifTrue, left) || (branch.ifFalse && !self(self, *branch.ifFalse, right))) {
          return false;
        }
        break;
      }
      case StatementKind::Case: {
        const auto& branch = stmt.as<CaseStatement>();
        if (!readable(branch.expr)) {
          return false;
        }
        for (const auto& item : branch.items) {
          auto arm = written;
          if (!std::ranges::all_of(item.expressions, [&](auto e) { return readable(*e); }) || !self(self, *item.stmt, arm)) {
            return false;
          }
        }
        auto other = written;
        if (branch.defaultCase && !self(self, *branch.defaultCase, other)) {
          return false;
        }
        break;
      }
      default: return false;
    }
    definite_blocking_writes(stmt, written, [](const CaseStatement&) { return false; }, true, false, true);
    return true;
  };
  return cache[&sub] = check(check, sub.getBody(), known) && known.contains(sub.returnValVar);
}

// Collects every unpacked-array element-select in the module along with its
// selector, plus the set of for-loop INDUCTION variables, so the caller can
// classify each array as constant- or runtime-indexed (a selector that folds,
// or references only loop-induction vars / params / genvars, is constant after
// the reader unrolls). Recurses through generate instances.
// `$past(x, n)` needs a HISTORY FLOP per depth, and the flops must be declared
// before the body that reads them and updated after it. So the calls are
// collected in a pre-scan: this records, per signal, the DEEPEST $past applied
// to it, which is the length of the shift chain to build.
//
// Only a plain signal reference is accepted. `$past(a && b)` would need the
// expression re-lowered inside the epilogue, in a scope where its operands may
// not be live; refusing it matches the Pyrope-side rule ("takes one signal, not
// an expression") and keeps a wrong answer from being invented.
struct Past_collector : public slang::ast::ASTVisitor<Past_collector, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_map<const slang::ast::ValueSymbol*, int> depth;  // symbol -> deepest n
  bool saw_unsupported = false;
  // --ignore-assertions: an assertion is neither lowered nor refused, so a `$past`/`$rose`
  // inside one must not mint a history flop (and its shift-chain update) that nothing reads.
  bool skip_assertions = false;

  void handle(const slang::ast::ConcurrentAssertionStatement& s) {
    if (!skip_assertions) {
      visitDefault(s);
    }
  }
  void handle(const slang::ast::ImmediateAssertionStatement& s) {
    if (!skip_assertions) {
      visitDefault(s);
    }
  }

  // A child instance keeps its own history flops; do not collect them here.
  void handle(const slang::ast::InstanceSymbol&) {}

  void handle(const slang::ast::CallExpression& e) {
    // $rose/$fell/$stable/$changed are one cycle of history each, so they need
    // a chain just as much as $past does. Collecting only $past left a design
    // that uses ONLY the edge forms with no history register declared, and the
    // lowering then refused with "not resolved to a history register".
    const auto nm = e.isSystemCall() ? e.getSubroutineName() : std::string_view{};
    if (nm == "$past" || nm == "$rose" || nm == "$fell" || nm == "$stable" || nm == "$changed") {
      auto args = e.arguments();
      if (!args.empty()) {
        int n = 1;
        if (nm == "$past" && args.size() >= 2) {
          // The collector has no EvalContext; a literal depth is a constant the
          // expression already carries. Anything else is refused at lowering.
          if (const auto* cv = args[1]->getConstant(); cv != nullptr && cv->isInteger()) {
            if (auto i = cv->integer().as<int>(); i && *i >= 0) {
              n = *i;
            } else {
              saw_unsupported = true;
            }
          } else {
            saw_unsupported = true;
          }
        }
        if (args[0]->kind == slang::ast::ExpressionKind::NamedValue) {
          const auto& sym = args[0]->as<slang::ast::NamedValueExpression>().symbol;
          auto& d = depth[&sym];
          d = std::max(d, n);
        } else {
          saw_unsupported = true;
        }
      }
    }
    visitDefault(e);
  }
};

struct Array_index_collector : public slang::ast::ASTVisitor<Array_index_collector, slang::ast::VisitFlags::AllGood> {
  std::vector<std::pair<const slang::ast::ValueSymbol*, const slang::ast::Expression*>> selects;
  // Element-selects whose base is a PACKED array with a >1-bit element (a true
  // `[N][W]`, W>1) — a candidate register file. Classified the same way as
  // unpacked selects; a runtime selector marks the base for memory-ization.
  std::vector<std::pair<const slang::ast::ValueSymbol*, const slang::ast::Expression*>> packed_selects;
  absl::flat_hash_set<const slang::ast::Symbol*> loop_vars;

  void handle(const slang::ast::ForLoopStatement& f) {
    for (const auto* lv : f.loopVars) {  // `for (int i = ...)` header-declared counters
      loop_vars.insert(lv);
    }
    for (const auto* ie : f.initializers) {  // `for (i = ...)` counters declared outside the header
      if (ie->kind == ExpressionKind::Assignment) {
        const auto& a = ie->as<slang::ast::AssignmentExpression>();
        if (a.left().kind == ExpressionKind::NamedValue) {
          loop_vars.insert(&a.left().as<slang::ast::NamedValueExpression>().symbol);
        }
      }
    }
    visitDefault(f);
  }

  void handle(const slang::ast::ElementSelectExpression& es) {
    const auto& bct = es.value().type->getCanonicalType();
    if (bct.isUnpackedArray()) {
      if (const auto* sym = lhs_base_symbol(es.value())) {
        selects.emplace_back(sym, &es.selector());
      }
    } else if (bct.isPackedArray() && bct.kind == slang::ast::SymbolKind::PackedArrayType
               && bct.as<slang::ast::PackedArrayType>().elementType.getCanonicalType().getBitWidth() > 1) {
      // Element-select of a packed 2-D array (`[N][W]`, W>1): an element access,
      // not a bit-select. A runtime selector makes this a memory candidate.
      if (const auto* sym = lhs_base_symbol(es.value())) {
        packed_selects.emplace_back(sym, &es.selector());
      }
    }
    visitDefault(es);
  }
};

// Every WHOLE-symbol assignment (`sym <= rhs`, the LHS is the bare name) with
// its right-hand side. Used to spot a packed-array reg that is loaded with a
// PER-ELEMENT constant pattern — the async-reset shape firtool emits for an
// index-initialized pointer vector:
//
//   if (reset) deqPtrVec <= '{'{flag:0,value:7}, … '{flag:0,value:0}};
//
// A reset value rides a SCALAR `initial` attr, and on `reg x:[N]uW` a scalar
// initial BROADCASTS to every entry, so such an array cannot be spelled as a
// Pyrope array yet (see lower_members).
struct Whole_store_collector : public slang::ast::ASTVisitor<Whole_store_collector, slang::ast::VisitFlags::AllGood> {
  std::vector<std::pair<const slang::ast::ValueSymbol*, const slang::ast::Expression*>> stores;
  // Every symbol written at all, whole or per element. A reset arm that loads
  // an array one entry at a time (`if (rst) arr[k] <= k;`) still gives that
  // array a reset, even though it never appears in `stores`.
  absl::flat_hash_set<const slang::ast::ValueSymbol*> touched;

  void touch(const slang::ast::Expression& target) {
    if (target.kind == ExpressionKind::Conversion) {
      touch(target.as<slang::ast::ConversionExpression>().operand());
    } else if (target.kind == ExpressionKind::Concatenation) {
      for (const auto* op : target.as<slang::ast::ConcatenationExpression>().operands()) {
        touch(*op);
      }
    } else if (target.kind == ExpressionKind::SimpleAssignmentPattern) {
      for (const auto* op : target.as<slang::ast::SimpleAssignmentPatternExpression>().elements()) {
        touch(slang_release::output_target(*op));
      }
    } else if (const auto* base = lhs_base_symbol(target)) {
      touched.insert(base);
    }
  }

  void handle(const slang::ast::AssignmentExpression& a) {
    const slang::ast::Expression* l = &a.left();
    while (l->kind == ExpressionKind::Conversion) {
      l = &l->as<slang::ast::ConversionExpression>().operand();
    }
    if (l->kind == ExpressionKind::NamedValue) {
      stores.emplace_back(&l->as<slang::ast::NamedValueExpression>().symbol, &a.right());
    }
    touch(*l);
    visitDefault(a);
  }
};

// Loop iterations one `initial` block can have: as many as the bits of the
// largest contents that are kept (carries_contents).
constexpr int64_t kInitial_loop_iterations = int64_t{1} << 20;

// Every variable that running a statement can change: assignment targets (an
// output argument is one), `++`/`--` operands, and what a called task writes.
struct Initial_write_collector : public slang::ast::ASTVisitor<Initial_write_collector, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_set<const slang::ast::ValueSymbol*> written;
  absl::flat_hash_set<const slang::ast::SubroutineSymbol*> called;

  void target(const slang::ast::Expression& e) {
    if (e.kind == ExpressionKind::Conversion) {
      target(e.as<slang::ast::ConversionExpression>().operand());
    } else if (e.kind == ExpressionKind::Concatenation) {
      for (const auto* op : e.as<slang::ast::ConcatenationExpression>().operands()) {
        target(*op);
      }
    } else if (const auto* base = lhs_base_symbol(e)) {
      written.insert(base);
    } else {
      // A pattern or a streaming target: over-approximate with every name in it.
      struct Names : public slang::ast::ASTVisitor<Names, slang::ast::VisitFlags::AllGood> {
        absl::flat_hash_set<const slang::ast::ValueSymbol*>* out = nullptr;
        void handle(const slang::ast::ValueExpressionBase& v) { out->insert(&v.symbol); }
      } names;
      names.out = &written;
      e.visit(names);
    }
  }
  void handle(const slang::ast::AssignmentExpression& a) {
    target(a.left());
    visitDefault(a);
  }
  void handle(const slang::ast::UnaryExpression& u) {
    if (slang::ast::OpInfo::isLValue(u.op)) {
      target(u.operand());
    }
    visitDefault(u);
  }
  void handle(const slang::ast::CallExpression& c) {
    if (!c.isSystemCall()) {
      const auto* sub = std::get<const slang::ast::SubroutineSymbol*>(c.subroutine);
      if (called.insert(sub).second) {
        sub->getBody().visit(*this);
      }
    }
    visitDefault(c);
  }
};

// True iff every symbol the selector references is statically resolvable once
// the reader unrolls loops: a for-loop induction var, a genvar, a parameter, or
// an enum value. A reference to any genuine runtime signal (net / port /
// register / module variable) makes the index runtime — keep that array a
// memory (dynamic-shift flattening mismatches; cf. the `tuplish` regression).
struct Static_selector_scan : public slang::ast::ASTVisitor<Static_selector_scan, slang::ast::VisitFlags::AllGood> {
  const absl::flat_hash_set<const slang::ast::Symbol*>* loop_vars = nullptr;
  bool all_static = true;

  void handle(const slang::ast::ValueExpressionBase& e) {
    const auto k = e.symbol.kind;
    if (k != slang::ast::SymbolKind::Genvar && k != slang::ast::SymbolKind::Parameter && k != slang::ast::SymbolKind::EnumValue
        && !loop_vars->contains(&e.symbol)) {
      all_static = false;
    }
  }
};

// Collect every NamedValue leaf symbol referenced by an expression subtree.
struct Named_value_collector : public slang::ast::ASTVisitor<Named_value_collector, slang::ast::VisitFlags::AllGood> {
  std::vector<const slang::ast::ValueSymbol*> syms;
  void handle(const slang::ast::NamedValueExpression& e) {
    syms.push_back(&e.symbol);
    visitDefault(e);
  }
};

// The per-module struct-usage pre-scan (Slang_module_state::Struct_use): ONE
// body walk records, per packed-struct VARIABLE, how it is accessed —
//   field_read    the base symbol of a member access `x.field`;
//   deep_accessed a select/member access whose base is itself a member access
//                 (`c0.field[i]`, `c0.field.sub`): the per-field bundle path only
//                 resolves single-level `c0.field`, so a deeper access roots at a
//                 FLAT bus and collides with the bundle leaves;
//   deep_written  an lvalue below top level (`io.sub.x = v`, `io.f[i] = v`): the
//                 bundle path has no whole-struct net for resolve_packed_lvalue
//                 to root the read-modify-write on (a deep READ is safe — it
//                 routes through the leaf; see field_forces_flat_bus /
//                 is_scalar_struct_var);
//   whole_copied  any struct read as a whole (bare RHS name) and the destination
//                 of a bare-name `dst = src` copy: the bundle path detuples per
//                 top-level field and would silently DROP a nested-struct/array
//                 field, so the copy keeps a flat bus.
// `pattern_assigned` comes from collect_struct_pattern_assigns (continuous
// assigns only).
struct Struct_use_collector : public slang::ast::ASTVisitor<Struct_use_collector, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Slang_module_state::Struct_use>* out = nullptr;

  Slang_module_state::Struct_use* use_of(const slang::ast::Expression& base) {
    const auto* sym = lhs_base_symbol(base);
    return sym == nullptr ? nullptr : &(*out)[sym];
  }
  // `base` is what a select/member access sits on.
  void note_deep_access(const slang::ast::Expression& base) {
    if (base.kind == slang::ast::ExpressionKind::MemberAccess) {
      if (auto* u = use_of(base.as<slang::ast::MemberAccessExpression>().value())) {
        u->deep_accessed = true;
      }
    }
  }
  // `base` is what the OUTERMOST lvalue select/member sits on; the write is
  // deep when that base is itself a member/element/range select.
  void note_deep_write(const slang::ast::Expression& base) {
    if (base.kind == slang::ast::ExpressionKind::MemberAccess || base.kind == slang::ast::ExpressionKind::ElementSelect
        || base.kind == slang::ast::ExpressionKind::RangeSelect) {
      if (auto* u = use_of(base)) {
        u->deep_written = true;
      }
    }
  }
  void note_lhs(const slang::ast::Expression& lhs) {
    switch (lhs.kind) {
      case slang::ast::ExpressionKind::MemberAccess : note_deep_write(lhs.as<slang::ast::MemberAccessExpression>().value()); return;
      case slang::ast::ExpressionKind::ElementSelect: note_deep_write(lhs.as<slang::ast::ElementSelectExpression>().value()); return;
      case slang::ast::ExpressionKind::RangeSelect  : note_deep_write(lhs.as<slang::ast::RangeSelectExpression>().value()); return;
      case slang::ast::ExpressionKind::Conversion   : note_lhs(lhs.as<slang::ast::ConversionExpression>().operand()); return;
      case slang::ast::ExpressionKind::Concatenation:
        for (const auto* op : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
          note_lhs(*op);
        }
        return;
      default: return;
    }
  }
  void note_whole(const slang::ast::Expression& e) {
    if (e.kind == slang::ast::ExpressionKind::NamedValue) {
      const auto& nv = e.as<slang::ast::NamedValueExpression>();
      if (nv.symbol.getType().getCanonicalType().isStruct()) {
        (*out)[&nv.symbol].whole_copied = true;
      }
    }
  }

  void handle(const slang::ast::MemberAccessExpression& ma) {
    if (auto* u = use_of(ma.value())) {
      u->field_read = true;
    }
    note_deep_access(ma.value());
    visitDefault(ma);
  }
  void handle(const slang::ast::ElementSelectExpression& e) {
    note_deep_access(e.value());
    visitDefault(e);
  }
  void handle(const slang::ast::RangeSelectExpression& e) {
    note_deep_access(e.value());
    visitDefault(e);
  }
  void handle(const slang::ast::AssignmentExpression& a) {
    note_lhs(a.left());
    // A struct read as a whole (bare RHS name) keeps a flat bus so read_struct_whole
    // reassembles it. Its DESTINATION is a genuine whole-copy only when the RHS is
    // ALSO a bare struct name (`dst = src`) — a pattern assign `io = '{...}` is
    // per-field driven, so its bare-name LHS must NOT be flagged (that false
    // positive kept Type B nested-struct io bundles flat; small_todo_working.md
    // "Type B" — `io` looked whole-copied purely because of its own `'{...}` LHS).
    note_whole(a.right());
    const slang::ast::Expression* r = &a.right();
    while (r->kind == slang::ast::ExpressionKind::Conversion) {
      r = &r->as<slang::ast::ConversionExpression>().operand();
    }
    if (r->kind == slang::ast::ExpressionKind::NamedValue && r->as<slang::ast::NamedValueExpression>().symbol.getType().getCanonicalType().isStruct()) {
      note_whole(a.left());  // genuine `dst = src` copy destination
    }
    visitDefault(a);
  }
};

// A write through a MULTI-ELEMENT range select of the whole array
// (`arr[2:1] <= v`). Only the FLAT bus representation lowers that write
// correctly -- set_mask composes it -- so such an array must be kept out of the
// packed-2D memory classifier below: a Memory has one write port per element
// store and nowhere to put `arr[2:1] <= v`, and the write is then silently
// dropped (the memory instantiates with `wr_enable_0(1'b0)`).
//
// This is all that survives of the packed-array SROA collector: the split it
// used to gate is gone, but the range-write refusal was never part of it -- it
// is a correctness bail that the memory classifier depends on.
struct Array_range_write_collector : public slang::ast::ASTVisitor<Array_range_write_collector, slang::ast::VisitFlags::AllGood> {
  // ALL THREE outputs are required. None is null-checked on purpose: a missing
  // `range_written` would silently drop a CORRECTNESS bail (the write vanishes),
  // which is strictly worse than crashing at the one call site that sets them.
  absl::flat_hash_set<const slang::ast::ValueSymbol*>* range_written = nullptr;
  // Packed arrays assigned as a WHOLE (`arr = <expr>` / `assign arr = '{...}`),
  // COUNTED. The Type-C self-reference check below needs the candidate list, and
  // it needs the count too: `whole_net_driver` returns the FIRST driver it
  // finds, so promoting a multiply-driven net to a single-driver Pyrope `wire`
  // would silently drop every other driver (the old SROA gate spelled this
  // `in.whole_drivers == 1`). This visitor is already walking every assignment.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, int>* whole_assigned = nullptr;
  // Packed arrays written through a PART of themselves (`arr[i] = v`,
  // `arr[i].f = v`, `arr[i][3:0] = v`). A Pyrope `wire` is single-driver by
  // contract, so the Type-C repair below must refuse an array that carries such
  // a write ALONGSIDE its whole-array driver -- the old SROA gate spelled the
  // same refusal as `!elem_written`.
  absl::flat_hash_set<const slang::ast::ValueSymbol*>* part_written = nullptr;

  // A packed array of genuine MULTI-BIT elements (a real 2-D array like
  // `[6:0][53:0]`), not a plain bus: `logic [1:0]` is a packed array of 1-bit
  // elements too, and its range writes are ordinary bit-slice writes.
  static bool is_candidate(const slang::ast::ValueSymbol& sym) {
    const auto& ct = sym.getType().getCanonicalType();
    if (!(ct.isPackedArray() && ct.isIntegral() && ct.getArrayElementType() != nullptr)) {
      return false;
    }
    return ct.getArrayElementType()->getBitWidth() > 1;
  }

  void handle(const slang::ast::AssignmentExpression& a) {
    const slang::ast::Expression* l = &a.left();
    while (l->kind == slang::ast::ExpressionKind::Conversion) {
      l = &l->as<slang::ast::ConversionExpression>().operand();
    }
    if (l->kind == slang::ast::ExpressionKind::NamedValue) {
      const auto& sym = l->as<slang::ast::NamedValueExpression>().symbol;
      if (is_candidate(sym)) {
        ++(*whole_assigned)[&sym];
      }
    }
    if (const auto* base = lhs_base_symbol(*l); base != nullptr && is_candidate(*base)) {
      if (l->kind != slang::ast::ExpressionKind::NamedValue) {
        part_written->insert(base);
      }
      const slang::ast::Expression* part = l;
      while (part != nullptr) {
        if (part->kind == slang::ast::ExpressionKind::ElementSelect) {
          part = &part->as<slang::ast::ElementSelectExpression>().value();
          continue;
        }
        if (part->kind == slang::ast::ExpressionKind::MemberAccess) {
          part = &part->as<slang::ast::MemberAccessExpression>().value();
          continue;
        }
        if (part->kind == slang::ast::ExpressionKind::RangeSelect) {
          const auto& rs = part->as<slang::ast::RangeSelectExpression>();
          // A range select DIRECTLY on the array spans whole elements
          // (`arr[2:1]`); one nested under an element select is a sub-element
          // bit slice (`arr[i][3:0]`), which the per-element write handles.
          if (rs.value().kind == slang::ast::ExpressionKind::NamedValue && lhs_base_symbol(rs.value()) == base) {
            range_written->insert(base);
          }
          part = &rs.value();
          continue;
        }
        break;
      }
    }
    visitDefault(a);
  }
};

// Sub-word (`arr[i][hi:lo] <= v`) writes to a packed 2-D reg, keyed by symbol.
//
// WHY THE MEMORY REPRESENTATION CARES. A memory-ized packed 2-D reg lowers a
// sub-word write one of two ways: a per-chunk write ENABLE (uniform,
// chunk-aligned slices — the SRAM byte-enable idiom), or a read-modify-write
// splice that writes the whole word back. Two RMW splices to one CLOCKED memory
// are correct (upass.tolg replays the earlier writes of the cycle into each
// splice's read-back, so they merge in program order), but each is a whole-word
// write port plus that replay logic, where a flat flop bus composes the
// splices as plain Set_masks. So an array carrying two or more splices stays a
// flop bus: a representation choice, not a correctness requirement.
//
// Per symbol: how many sub-word writes CANNOT be a per-chunk enable (dynamic
// in-word position, or a width that does not divide and align the word), plus
// the set of widths of the ones that can. Two non-chunk writes are two RMW
// splices into one word. Two chunk writes of DIFFERENT widths are
// unrepresentable: a memory carries ONE `wensize`.
//
// A write to a FIELD of an entry (`arr[i].f <= v`), or through several selects
// of it (`arr[i][j][3:0] <= v`), stores the whole array with that piece
// replaced. It cannot share a memory with a write port.
//
// The partial writes of an array with several write clocks are ports that
// enable just their bits (written_on_several_clocks), of any width.
struct Sub_word_write_collector : public slang::ast::ASTVisitor<Sub_word_write_collector, slang::ast::VisitFlags::AllGood> {
  struct Shape {
    int non_chunk = 0;
    absl::flat_hash_set<int64_t> chunk_widths;
    bool pieces = false;
    bool entries = false;  // by a write port
    bool whole_updates() const { return pieces && entries; }
    bool unrepresentable_as_memory() const { return non_chunk > 1 || chunk_widths.size() > 1 || whole_updates(); }
  };
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Shape>* widths = nullptr;
  // The caller's constant folder (Slang_context::try_eval_int): the collector
  // runs during the structural scan and has no eval context of its own.
  std::function<std::optional<int64_t>(const slang::ast::Expression&)> eval;

  // How does this lvalue write the entry of a packed array? A write port takes
  // a whole entry or one select of it.
  void note_access(const slang::ast::Expression& lhs) {
    if (lhs.kind == slang::ast::ExpressionKind::Concatenation) {
      for (const auto* lane : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
        note_access(*lane);
      }
      return;
    }
    bool field = false;
    int selects = 0;
    for (const auto* l = &lhs;; ++selects) {
      if (l->kind == slang::ast::ExpressionKind::Conversion) {
        l = &l->as<slang::ast::ConversionExpression>().operand();
        --selects;
      } else if (l->kind == slang::ast::ExpressionKind::MemberAccess) {
        field = true;
        l = &l->as<slang::ast::MemberAccessExpression>().value();
      } else if (l->kind == slang::ast::ExpressionKind::RangeSelect) {
        l = &l->as<slang::ast::RangeSelectExpression>().value();
      } else if (l->kind == slang::ast::ExpressionKind::ElementSelect) {
        l = &l->as<slang::ast::ElementSelectExpression>().value();
        if (l->kind == slang::ast::ExpressionKind::NamedValue) {
          auto& shape = (*widths)[&l->as<slang::ast::NamedValueExpression>().symbol];
          (field || selects > 1 ? shape.pieces : shape.entries) = true;
          return;
        }
      } else {
        return;
      }
    }
  }

  void handle(const slang::ast::AssignmentExpression& a) {
    note_access(a.left());
    const slang::ast::Expression* l = &a.left();
    while (l->kind == slang::ast::ExpressionKind::Conversion) {
      l = &l->as<slang::ast::ConversionExpression>().operand();
    }
    // `arr[elem][slice]` / `arr[elem][bit]`: a select whose BASE is itself an
    // element select of a packed 2-D array. `arr[elem]` alone is a whole-word
    // write and never takes the splice path.
    const slang::ast::Expression* base = nullptr;
    int64_t lo = -1;
    const int64_t wid = l->type == nullptr ? -1 : static_cast<int64_t>(l->type->getBitWidth());
    if (l->kind == slang::ast::ExpressionKind::ElementSelect) {
      const auto& es = l->as<slang::ast::ElementSelectExpression>();
      base = &es.value();
      if (auto ci = eval(es.selector())) {
        lo = *ci;
      }
    } else if (l->kind == slang::ast::ExpressionKind::RangeSelect) {
      const auto& rs = l->as<slang::ast::RangeSelectExpression>();
      base = &rs.value();
      if (rs.getSelectionKind() == slang::ast::RangeSelectionKind::Simple) {
        auto lft = eval(rs.left());
        auto rgt = eval(rs.right());
        if (lft && rgt) {
          lo = std::min(*lft, *rgt);
        }
      } else if (auto b = eval(rs.left()); b && wid > 0) {
        lo = rs.getSelectionKind() == slang::ast::RangeSelectionKind::IndexedUp ? *b : *b - (wid - 1);
      }
    }
    if (base != nullptr && base->kind == slang::ast::ExpressionKind::ElementSelect) {
      const auto& elem = base->as<slang::ast::ElementSelectExpression>();
      const auto& bct = elem.value().type->getCanonicalType();
      if (bct.isPackedArray() && bct.getArrayElementType() != nullptr && bct.getArrayElementType()->getBitWidth() > 1) {
        if (const auto* sym = lhs_base_symbol(elem.value()); sym != nullptr) {
          const auto& elem_ty = *bct.getArrayElementType();
          const int64_t word = static_cast<int64_t>(elem_ty.getBitWidth());
          const int64_t base_lo = elem_ty.hasFixedRange() ? static_cast<int64_t>(elem_ty.getFixedRange().lower()) : 0;
          auto& shape = (*widths)[sym];
          if (wid > 0 && lo >= base_lo && word % wid == 0 && (lo - base_lo) % wid == 0) {
            shape.chunk_widths.insert(wid);
          } else {
            ++shape.non_chunk;
          }
        }
      }
    }
    visitDefault(a);
  }
};

// Select packed-vector ports whose body repeatedly addresses constant bits.
// These are profitable leaf ports (the compressor-array xN_i[i] shape), unlike
// a vector used only as a whole value. Dynamic selects stay packed: expanding
// those would merely replace one indexed extraction with a large Hotmux.
struct Packed_vector_port_collector : public slang::ast::ASTVisitor<Packed_vector_port_collector, slang::ast::VisitFlags::AllGood> {
  struct Info {
    int static_selects = 0;
    bool dynamic_select = false;
  };
  const absl::flat_hash_set<const slang::ast::ValueSymbol*>* ports = nullptr;
  const absl::flat_hash_set<const slang::ast::Symbol*>* loop_vars = nullptr;
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Info> info;

  bool is_static(const slang::ast::Expression& selector) const {
    const slang::ast::Expression* s = &selector;
    while (s->kind == slang::ast::ExpressionKind::Conversion) {
      s = &s->as<slang::ast::ConversionExpression>().operand();
    }
    if (s->kind == slang::ast::ExpressionKind::IntegerLiteral) {
      return true;
    }
    Static_selector_scan scan;
    scan.loop_vars = loop_vars;
    s->visit(scan);
    return scan.all_static;
  }

  static bool is_plain_vector(const slang::ast::ValueSymbol& sym) {
    const auto& ct = sym.getType().getCanonicalType();
    return ct.isPackedArray() && ct.isIntegral() && ct.getArrayElementType() != nullptr && ct.getArrayElementType()->getBitWidth() == 1 && ct.getBitWidth() > 1
           && ct.getBitWidth() <= 256;
  }

  void handle(const slang::ast::ElementSelectExpression& expr) {
    if (expr.value().kind == slang::ast::ExpressionKind::NamedValue) {
      const auto& sym = expr.value().as<slang::ast::NamedValueExpression>().symbol;
      if (ports->contains(&sym) && is_plain_vector(sym)) {
        auto& use = info[&sym];
        if (is_static(expr.selector())) {
          ++use.static_selects;
        } else {
          use.dynamic_select = true;
        }
      }
    }
    visitDefault(expr);
  }

  void handle(const slang::ast::RangeSelectExpression& expr) {
    if (expr.value().kind == slang::ast::ExpressionKind::NamedValue) {
      const auto& sym = expr.value().as<slang::ast::NamedValueExpression>().symbol;
      if (ports->contains(&sym) && is_plain_vector(sym)) {
        info[&sym].dynamic_select = true;
      }
    }
    visitDefault(expr);
  }
};

// Single constant-style whole-net driver of a net/var: a `wire x = <expr>`
// initializer or an `assign x = <expr>` (whole net, not a partial select).
// Returns nullptr when none / ambiguous.
const slang::ast::Expression* whole_net_driver(const slang::ast::ValueSymbol& sym) {
  if (const auto* init = sym.getInitializer()) {
    return init;
  }
  const auto* scope = sym.getParentScope();
  if (scope == nullptr) {
    return nullptr;
  }
  for (const auto& member : scope->members()) {
    if (member.kind != slang::ast::SymbolKind::ContinuousAssign) {
      continue;
    }
    const auto& asn = member.as<slang::ast::ContinuousAssignSymbol>().getAssignment();
    if (asn.kind != ExpressionKind::Assignment) {
      continue;
    }
    const auto& ax = asn.as<slang::ast::AssignmentExpression>();
    if (ax.left().kind != ExpressionKind::NamedValue) {
      continue;  // partial-select driver is not a whole-net constant
    }
    if (&ax.left().as<slang::ast::NamedValueExpression>().symbol != &sym) {
      continue;
    }
    return &ax.right();
  }
  return nullptr;
}

// Driver census for a NET: how many WHOLE-net drivers it has (an initializer
// counts as one) and whether any continuous assign writes only a PART of it.
// `whole_net_driver` returns the FIRST driver it finds, so promoting a
// multiply-driven net to a single-driver Pyrope `wire` would silently drop the
// rest — the same refusal the packed-array Type-C gate spells as
// `whole_drivers == 1` plus `!part_written`. Nets cannot be assigned
// procedurally, so the continuous assigns are the complete driver set — but
// they do NOT all live in the net's own scope: a `generate` block can drive a
// module-level net, so the scan has to descend into instantiated generate
// scopes too. Missing one there would UNDERCOUNT and let a multiply-driven net
// be promoted to a single-driver Pyrope `wire`.
struct Net_driver_census {
  int whole = 0;
  bool part = false;
};
using Net_census_cache = absl::flat_hash_map<const slang::ast::Scope*, absl::flat_hash_map<const slang::ast::Symbol*, std::pair<int, bool>>>;
Net_driver_census net_driver_census(const slang::ast::ValueSymbol& sym, Net_census_cache& cache) {
  Net_driver_census out;
  if (sym.getInitializer() != nullptr) {
    ++out.whole;
  }
  const auto* parent = sym.getParentScope();
  if (parent == nullptr) {
    return out;
  }
  auto [it, inserted] = cache.try_emplace(parent);
  if (inserted) {
    // One scan indexes every target of the scope: a bare-name LHS adds a whole
    // driver to its symbol; any other LHS marks every symbol it names as
    // partially written (exactly what the per-net scan tested).
    auto& index = it->second;
    std::function<void(const slang::ast::Scope&)> scan = [&](const slang::ast::Scope& scope) {
      for (const auto& member : scope.members()) {
        if (member.kind == slang::ast::SymbolKind::GenerateBlock) {
          const auto& gen = member.as<slang::ast::GenerateBlockSymbol>();
          if (!gen.isUninstantiated) {
            scan(gen);
          }
          continue;
        }
        if (member.kind == slang::ast::SymbolKind::GenerateBlockArray) {
          for (const auto* entry : member.as<slang::ast::GenerateBlockArraySymbol>().entries) {
            scan(*entry);
          }
          continue;
        }
        if (member.kind != slang::ast::SymbolKind::ContinuousAssign) {
          continue;
        }
        const auto& asn = member.as<slang::ast::ContinuousAssignSymbol>().getAssignment();
        if (asn.kind != ExpressionKind::Assignment) {
          continue;
        }
        const auto* lhs = &asn.as<slang::ast::AssignmentExpression>().left();
        while (lhs->kind == ExpressionKind::Conversion) {
          lhs = &lhs->as<slang::ast::ConversionExpression>().operand();
        }
        if (lhs->kind == ExpressionKind::NamedValue) {
          ++index[&lhs->as<slang::ast::NamedValueExpression>().symbol].first;
          continue;
        }
        Named_value_collector nvc;  // a select/concat LHS: every symbol it names
        lhs->visit(nvc);
        for (const auto* s : nvc.syms) {
          index[s].second = true;
        }
      }
    };
    scan(*parent);
  }
  if (const auto f = it->second.find(&sym); f != it->second.end()) {
    out.whole += f->second.first;
    out.part = f->second.second;
  }
  return out;
}

// Driver lookup is shared by the self-reference queries for one module. A
// large reconvergent cone visits the same nets from many candidates; scanning
// every declaration for each visited net made Backend spend minutes here.
// Index each scope once, preserving whole_net_driver's initializer priority,
// first-assignment order, and exclusion of partial/select assignments.
struct Driver_read_cache {
  // Expression reads are immutable after elaboration. Cache them across
  // target queries; reconvergent generated datapaths otherwise revisit the
  // same AST thousands of times. unordered_map keeps references stable while
  // recursive driver queries add entries.
  std::unordered_map<const slang::ast::Expression*, std::vector<const slang::ast::ValueSymbol*>> expression_reads;

  const std::vector<const slang::ast::ValueSymbol*>& reads(const slang::ast::Expression& expr) {
    const auto [it, inserted] = expression_reads.try_emplace(&expr);
    if (inserted) {
      Named_value_collector nvc;
      expr.visit(nvc);
      it->second = std::move(nvc.syms);
    }
    return it->second;
  }

  absl::flat_hash_set<const slang::ast::Scope*> indexed_scopes;
  absl::flat_hash_map<const slang::ast::ValueSymbol*, const slang::ast::Expression*> drivers;

  const slang::ast::Expression* driver(const slang::ast::ValueSymbol& sym) {
    if (const auto* init = sym.getInitializer()) {
      return init;
    }
    const auto* scope = sym.getParentScope();
    if (scope == nullptr) {
      return nullptr;
    }
    if (indexed_scopes.insert(scope).second) {
      for (const auto& member : scope->members()) {
        if (member.kind != slang::ast::SymbolKind::ContinuousAssign) {
          continue;
        }
        const auto& asn = member.as<slang::ast::ContinuousAssignSymbol>().getAssignment();
        if (asn.kind != ExpressionKind::Assignment) {
          continue;
        }
        const auto& ax = asn.as<slang::ast::AssignmentExpression>();
        if (ax.left().kind == ExpressionKind::NamedValue) {
          const auto& assigned = ax.left().as<slang::ast::NamedValueExpression>().symbol;
          // A generated scope may assign a parent net. The original lookup
          // only searches the symbol's own scope; keep that same boundary.
          if (assigned.getParentScope() == scope) {
            drivers.try_emplace(&assigned, &ax.right());
          }
        }
      }
    }
    const auto it = drivers.find(&sym);
    return it == drivers.end() ? nullptr : it->second;
  }
};

// True iff `expr` reads `target` — directly, or transitively through the whole-net
// driver of any wire it references (bounded depth). Used to decide whether a
// per-element packed-array `'{...}`/`{...}` assignment is SELF-REFERENCING: an
// element driver that reads a sibling element of the same array (the false comb
// cycle), possibly through named intermediate wires (`{_T6, ...}` where
// `_T6 = f(arr[5])`, CIRCT's shift-network shape). ONLY such an array benefits
// from the per-element leaf split; a non-self-ref per-element array (independent
// elements) keeps its flat-bus lowering (bundling it into a wire tuple whose reads
// later inline away leaves a write-only tuple the prp_writer round-trip cannot
// recompile — the DivUnit `mNeg` / DataPath `fpRfWdata` regression).
bool driver_reads_target(const slang::ast::Expression& expr, const slang::ast::ValueSymbol& target,
                         absl::flat_hash_set<const slang::ast::ValueSymbol*>& visiting, Driver_read_cache& cache, int depth) {
  if (depth > 16) {
    return false;
  }
  for (const auto* s : cache.reads(expr)) {
    if (s == &target) {
      return true;
    }
    if (!visiting.insert(s).second) {
      continue;
    }
    if (const auto* d = cache.driver(*s)) {
      if (driver_reads_target(*d, target, visiting, cache, depth + 1)) {
        return true;
      }
    }
  }
  return false;
}

// Per-attempt state shared by every seed_const_net frame of ONE fold.
struct Seed_memo {
  // A shared non-constant cone can be reached from thousands of reset-value
  // candidates. Remembering the negative result keeps this fold linear: without
  // it a diamond-shaped datapath is traversed exponentially and every failed
  // eval grows EvalContext::Diagnostics (EnqEntry_4 reached tens of GB).
  absl::flat_hash_set<const slang::ast::ValueSymbol*> failed;
  // A leaf that could not be seeded does NOT always make its reader
  // non-constant: a conditional with a constant condition, a `$bits()` type
  // query and a replication count never evaluate the operand that failed
  // (`assign cw = ONE ? 8'hA5 : d;` used as an async-reset value). Attempt the
  // fold anyway, under a small per-fold budget so a big shared RUNTIME cone
  // still bails out quickly instead of being re-walked for every candidate.
  int spec_evals_left = 256;
  // A refusal caused by the DEPTH cap is a property of the path, not of the
  // symbol, so it must not be memoized (the same guard graph/split_selfref
  // spells `cap_hit == cap_before`). A `visiting` cycle IS a property of the
  // symbol -- a net on a comb cycle depends on itself -- and stays memoized.
  bool depth_capped = false;
  // Nets that several writers define: no writer alone gives their value.
  const slang_release::Info* release = nullptr;
  // Variables an `initial` block writes: their declaration initializer is only
  // the value they have before it runs.
  const absl::flat_hash_set<const slang::ast::ValueSymbol*>* initial_written = nullptr;
};

bool seed_const_net(const slang::ast::ValueSymbol& sym, slang::ast::EvalContext& ctx, absl::flat_hash_set<const slang::ast::ValueSymbol*>& visiting,
                    Seed_memo& memo, int depth);

// One dependency of a constant-fold: true when it needs no seeding at all
// (already an EvalContext local, or a Parameter/EnumValue/Genvar that
// NamedValueExpression::eval resolves directly) or when seeding it worked.
bool seed_dep(const slang::ast::ValueSymbol& dep, slang::ast::EvalContext& ctx, absl::flat_hash_set<const slang::ast::ValueSymbol*>& visiting, Seed_memo& memo,
              int depth) {
  if (ctx.findLocal(&dep) != nullptr) {
    return true;
  }
  const auto kind = dep.kind;
  if (kind == slang::ast::SymbolKind::Parameter || kind == slang::ast::SymbolKind::EnumValue || kind == slang::ast::SymbolKind::Genvar) {
    return true;
  }
  return seed_const_net(dep, ctx, visiting, memo, depth);
}

// Seed a net/var's constant value into `ctx` (as an EvalContext local) by
// chasing its whole-net driver, recursively seeding the driver's own net
// leaves first. Best-effort: returns true if `sym` got a constant value.
bool seed_const_net(const slang::ast::ValueSymbol& sym, slang::ast::EvalContext& ctx, absl::flat_hash_set<const slang::ast::ValueSymbol*>& visiting,
                    Seed_memo& memo, int depth) {
  if (ctx.findLocal(&sym) != nullptr) {
    return true;
  }
  if (memo.failed.contains(&sym) || (memo.release != nullptr && memo.release->shared.contains(&sym))
      || (memo.initial_written != nullptr && memo.initial_written->contains(&sym))) {
    return false;
  }
  if (depth > 64) {
    memo.depth_capped = true;
    return false;
  }
  if (!visiting.insert(&sym).second) {
    return false;  // cycle
  }
  const bool capped_before = memo.depth_capped;
  bool ok = false;
  if (const auto* drv = whole_net_driver(sym)) {
    Named_value_collector col;
    drv->visit(col);
    bool deps_ready = true;
    for (const auto* dep : col.syms) {
      // A runtime value must have a constant whole-net driver we can seed;
      // otherwise evaluating `drv` USUALLY fails and appends a diagnostic to
      // EvalContext...
      if (dep != &sym && !seed_dep(*dep, ctx, visiting, memo, depth + 1)) {
        deps_ready = false;
        break;
      }
    }
    // ...USUALLY, not always: see Seed_memo::spec_evals_left.
    if (!deps_ready && memo.spec_evals_left > 0) {
      --memo.spec_evals_left;
      deps_ready = true;
    }
    if (deps_ready) {
      auto cv = drv->eval(ctx);
      if (!cv.bad()) {
        ctx.createLocal(&sym, std::move(cv));
        ok = true;
      }
    }
  }
  visiting.erase(&sym);
  if (!ok && memo.depth_capped == capped_before) {
    memo.failed.insert(&sym);
  }
  return ok;
}

// The generate-scope half of every member walk in this file: recurse `fn` into an
// INSTANTIATED GenerateBlock, or into every entry of a GenerateBlockArray (an
// uninstantiated array simply has no entries). Returns true when `member` WAS a
// generate scope, i.e. the caller is done with it and should `continue`.
// collect_struct_pattern_assigns and hoist_muts deliberately do NOT use this: the
// first chains the two cases into an else-if ladder, the second maintains
// genblk_prefix_ around each entry.
template <typename Fn>
bool visit_generate_scope(const slang::ast::Symbol& member, Fn&& fn) {
  if (member.kind == slang::ast::SymbolKind::GenerateBlock) {
    const auto& gen = member.as<slang::ast::GenerateBlockSymbol>();
    if (!gen.isUninstantiated) {
      fn(gen);
    }
    return true;
  }
  if (member.kind == slang::ast::SymbolKind::GenerateBlockArray) {
    for (const auto* entry : member.as<slang::ast::GenerateBlockArraySymbol>().entries) {
      fn(*entry);
    }
    return true;
  }
  return false;
}

// Entries of a (multi-dimensional) unpacked array; 1 for any other type.
int64_t unpacked_entries(const slang::ast::Type& type) {
  int64_t entries = 1;
  for (const auto* t = &type.getCanonicalType(); t->kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType;) {
    const auto& arr = t->as<slang::ast::FixedSizeUnpackedArrayType>();
    entries *= static_cast<int64_t>(arr.range.width());
    t = &arr.elementType.getCanonicalType();
  }
  return entries;
}

// A declaration initializer and the variable it gives a value to. An output
// port keeps the one of `output reg [7:0] q = 8'h35` on the port, not on its
// variable. (An input port's is the default of an unconnected port.)
std::pair<const slang::ast::ValueSymbol*, const slang::ast::Expression*> declaration_initializer(const slang::ast::Symbol& member) {
  if (member.kind == slang::ast::SymbolKind::Variable) {
    const auto& var = member.as<slang::ast::VariableSymbol>();
    return {&var, var.getInitializer()};
  }
  if (member.kind == slang::ast::SymbolKind::Port) {
    const auto& port = member.as<slang::ast::PortSymbol>();
    if (port.direction == slang::ast::ArgumentDirection::Out && port.internalSymbol != nullptr
        && port.internalSymbol->kind == slang::ast::SymbolKind::Variable) {
      return {&port.internalSymbol->as<slang::ast::VariableSymbol>(), port.getInitializer()};
    }
  }
  return {nullptr, nullptr};
}

// An array's power-on contents as the packed `initial=` literal (docs
// 08-memories: entry 0 in the low `bits`): entry k fills bits [k*bits,
// (k+1)*bits), each value resized to `bits` by its OWN sign. An x or z bit is
// `?`, and an entry the source never specified is 0. `reversed` puts entry 0 in the HIGH bits, where
// an ascending `[0:N-1]` range packs it. Built as text in one linear pass: a
// Dlop shift/or per entry is quadratic in the memory's size.
std::string packed_mem_contents(const std::map<int64_t, slang::SVInt>& vals, int64_t size, int bits, bool reversed = false) {
  const int64_t total = size * bits;
  std::vector<uint64_t> words(static_cast<size_t>((total + 63) / 64), 0);
  std::vector<int64_t> unknown;
  for (const auto& [k, v] : vals) {
    if (k < 0 || k >= size) {
      continue;  // out of the declared range: a Verilog write that does nothing
    }
    auto entry = v.resize(static_cast<slang::bitwidth_t>(bits));
    if (entry.hasUnknown()) {
      for (int b = 0; b < bits; ++b) {
        if (const auto bit = entry[b]; bit.isUnknown()) {
          unknown.push_back((reversed ? size - 1 - k : k) * bits + b);
        }
      }
      entry.flattenUnknowns();
    }
    const uint64_t* raw = entry.getRawPtr();
    for (int b = 0; b < bits; ++b) {
      if (((raw[b / 64] >> (b % 64)) & 1) != 0) {
        const int64_t pos = (reversed ? size - 1 - k : k) * bits + b;
        words[static_cast<size_t>(pos / 64)] |= uint64_t{1} << (pos % 64);
      }
    }
  }
  if (!unknown.empty()) {
    std::string digits(static_cast<size_t>(total), '0');  // most significant first
    for (int64_t pos = 0; pos < total; ++pos) {
      if (((words[static_cast<size_t>(pos / 64)] >> (pos % 64)) & 1) != 0) {
        digits[static_cast<size_t>(total - 1 - pos)] = '1';
      }
    }
    for (const auto pos : unknown) {
      digits[static_cast<size_t>(total - 1 - pos)] = '?';
    }
    return "0ub" + digits;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  for (int64_t nib = (total + 3) / 4 - 1; nib >= 0; --nib) {
    const int64_t pos = nib * 4;
    const auto digit = (words[static_cast<size_t>(pos / 64)] >> (pos % 64)) & 0xF;
    if (hex.empty() && digit == 0) {
      continue;
    }
    hex.push_back(kHex[digit]);
  }
  return hex.empty() ? "0" : "0x" + hex;
}

}  // namespace

// Does the constant `image` (packed as packed_mem_contents does) give every bit
// that `vals` specifies the value it has there?
bool Slang_context::contents_agree(const std::map<int64_t, slang::SVInt>& vals, std::string_view image, int64_t size, int bits, bool reversed) {
  const auto whole = Dlop::from_pyrope(image);
  return whole && !whole->is_invalid() && std::all_of(vals.begin(), vals.end(), [&](const auto& kv) {
           if (kv.first < 0 || kv.first >= size) {
             return true;
           }
           auto want = kv.second.resize(static_cast<slang::bitwidth_t>(bits));
           want.setSigned(false);
           const auto decl = Dlop::from_pyrope(const_text(want));
           const auto lsb = static_cast<int>((reversed ? size - 1 - kv.first : kv.first) * bits);
           const auto have = whole->get_mask_op_opt(lsb, lsb + bits);
           return decl && have && !decl->eq_op(*have)->is_known_false();
         });
}

// Fold a constant expression, chasing constant net/var drivers. firtool factors
// async-reset *values* through named constant wires (`commitStack <=
// _commitStack_WIRE;` where `_commitStack_WIRE = {e15,...,e0}` and each
// `e = '{retAddr: addr_n, ctr: 0}` and `addr_n = _GEN` and `_GEN = '{addr: 0}`):
// the RHS is a composite expression (concat / struct pattern) whose *leaves* are
// constant nets that plain expr.eval() returns `bad` for. We seed every reachable
// constant net leaf into an IsScript EvalContext (so NamedValue::eval consults
// the seeded locals) and let slang fold the whole composite with correct
// width/packing semantics. Genuinely runtime leaves stay unseeded -> eval bad ->
// nullopt -> the caller emits unsupported-async-load.
std::optional<slang::ConstantValue> Slang_context::try_eval_const_net(const slang::ast::Expression& expr, int /*depth*/) {
  if (auto cv = try_eval(expr); cv) {
    return cv;  // already fully constant
  }
  if (body_ == nullptr) {
    return std::nullopt;
  }
  // IsScript bypasses NamedValueExpression::checkConstant so seeded module-level
  // nets resolve via findLocal.
  slang::ast::EvalContext ctx(body_->asSymbol(), slang::ast::EvalFlags::IsScript);
  absl::flat_hash_set<const slang::ast::ValueSymbol*> visiting;
  Seed_memo memo;
  memo.release = rel_;
  memo.initial_written = &initial_written_;
  Named_value_collector col;
  expr.visit(col);
  for (const auto* dep : col.syms) {
    // Best-effort, deliberately: `expr` itself may never READ the leaf that
    // could not be seeded (`{$bits(runtime_net){1'b0}}`, a conditional with a
    // constant condition). Let the single eval below decide -- that is one
    // eval per fold, so the memo still keeps this attempt linear.
    (void)seed_dep(*dep, ctx, visiting, memo, 0);
  }
  auto cv = expr.eval(ctx);
  if (cv.bad()) {
    return std::nullopt;
  }
  return cv;
}

// Interface connections supply types and symbol identities beyond value parameters.
// Slang's canonical module body can belong to another connected interface shape.
const slang::ast::InstanceBodySymbol* lowering_body(const slang::ast::InstanceSymbol& symbol) {
  for (const auto* port : symbol.body.getPortList()) {
    if (port->kind == SymbolKind::InterfacePort) {
      return &symbol.body;
    }
  }
  const auto* canonical = symbol.getCanonicalBody();
  return canonical ? canonical : &symbol.body;
}

// Helpers for hierarchical reads into a child instance (see scan_hier_refs).
static bool is_xmr_kind(const slang::ast::Symbol& sym) { return sym.kind == SymbolKind::Variable || sym.kind == SymbolKind::Net; }

// Path of `leaf` below `inst` ("id_stage_i.instr_executing" below ibex_core).
static std::string xmr_rel(const slang::ast::Symbol& leaf, const slang::ast::InstanceSymbol& inst) {
  const auto full = leaf.getHierarchicalPath();
  const auto pre = inst.getHierarchicalPath();
  return full.size() > pre.size() && full.starts_with(pre) ? full.substr(pre.size() + 1) : full;
}

// Encode a path injectively as a plain identifier. Escape '_' too: flattening
// punctuation to it aliases a nested `a.q` with an unrelated signal `a_q`.
static std::string xmr_ident(std::string_view path) {
  std::string out;
  constexpr char hex[] = "0123456789abcdef";
  for (const unsigned char c : path) {
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
      out += static_cast<char>(c);
    } else {
      out += '_';
      out += hex[c >> 4];
      out += hex[c & 0xf];
    }
  }
  return out;
}

static std::string xmr_port(const slang::ast::InstanceBodySymbol& body, std::string_view rel) {
  auto port = "xmr__" + xmr_ident(rel);
  // Encoded paths never end in '_', so this suffix cannot collide with a
  // different generated export. Real ports retain their names and bindings.
  while (body.findPort(port) != nullptr) {
    port += '_';
  }
  return port;
}

std::string Slang_context::module_name_of(const slang::ast::InstanceSymbol& symbol) {
  const auto* body = lowering_body(symbol);
  auto it = module_names_.find(body);
  if (it != module_names_.end()) {
    return it->second;
  }
  // Distinct parameterizations of one definition need distinct unit names;
  // the first (or only) body keeps the verilog name so --top/LEC line up.
  std::string base{symbol.getDefinition().name};
  std::string name = base;
  int n = 0;
  while (module_names_used_.contains(name)) {
    name = absl::StrCat(base, "_p", ++n);
  }
  module_names_used_.insert(name);
  module_names_.emplace(body, name);
  return name;
}

livehd::synth_attr::Policy Slang_context::synth_attributes(std::span<const slang::ast::AttributeSymbol* const> attrs, int rank) {
  livehd::synth_attr::Policy p;
  for (const auto* attr : attrs) {
    const bool routing_protection = attr->name == "dont_touch" || attr->name == "DONT_TOUCH";
    if (!routing_protection && !attr->name.starts_with("synth.")) {
      continue;
    }
    // Import conventional protection into the routing policy. This does not
    // promise preservation of the original cells through synthesis mapping.
    const std::string key{routing_protection ? "preroute_exclude" : attr->name.substr(6)};
    const auto& cv = attr->getValue();
    std::string value;
    const auto* syntax = attr->getSyntax();
    bool quoted = false;
    if (syntax && syntax->kind == slang::syntax::SyntaxKind::AttributeSpec) {
      const auto& spec = syntax->as<slang::syntax::AttributeSpecSyntax>();
      quoted = spec.value && spec.value->expr->kind == slang::syntax::SyntaxKind::StringLiteralExpression;
    }
    if (cv.isString() || quoted) {
      const auto string_value = cv.convertToStr();
      value = livehd::synth_attr::quote(string_value.str());
      if (routing_protection) {
        std::string flag{string_value.str()};
        std::transform(flag.begin(), flag.end(), flag.begin(), [](unsigned char c) { return std::tolower(c); });
        if (flag == "true" || flag == "yes" || flag == "1") {
          value = "true";
        } else if (flag == "false" || flag == "no" || flag == "0") {
          value = "false";
        }
      }
    } else if (cv.isInteger()) {
      auto v = cv.integer().as<int64_t>();
      if (!v) {
        emit_unsupported(attr->location, "synth-value", "synthesis attribute must have a known integer/string value");
        continue;
      }
      if (key == "ware" || key == "preroute_exclude") {
        value = *v ? "true" : "false";
      } else {
        value = std::to_string(*v);
      }
    } else {
      emit_unsupported(attr->location, "synth-value", "synthesis attributes require a literal scalar");
      continue;
    }
    try {
      livehd::synth_attr::validate(key, value);
    } catch (const std::exception& e) {
      emit_unsupported(attr->location, "synth-value", e.what());
      continue;
    }
    if (!p.emplace(key, livehd::synth_attr::Hint{value, rank}).second) {
      emit_unsupported(attr->location, "synth-duplicate", "duplicate synthesis attribute");
    }
  }
  return p;
}
void Slang_context::emit_synth_marker(const livehd::synth_attr::Policy& policy, std::string_view target) {
  if (policy.empty()) {
    return;
  }
  if (target.empty()) {
    auto idx = builder_.add_child(Lnast_ntype::create_attr_set());
    builder_.lnast->add_child(idx, Lnast_node::create_ref(builder_.create_lnast_tmp()));
    builder_.lnast->add_child(idx, Lnast_node::create_const("__synth_scope"));
    builder_.lnast->add_child(idx, Lnast_node::create_const("'" + livehd::synth_attr::encode(policy) + "'"));
  } else {
    for (const auto& [key, h] : policy) {
      auto idx = builder_.add_child(Lnast_ntype::create_attr_set());
      builder_.lnast->add_child(idx, Lnast_node::create_ref(target));
      builder_.lnast->add_child(idx, Lnast_node::create_const("synth." + key));
      builder_.lnast->add_child(idx, Lnast_node::create_const(h.value));
    }
  }
}

static constexpr std::string_view kInoutHint
    = "--set compile.slang.inout_pair=true lowers it as an input and an output with drive masks, and "
      "--set compile.slang.inout_as_driven=true as the direction the module uses";

void Slang_context::emit_module_io(const slang::ast::InstanceSymbol& symbol, const Lnast_nid& in_tup, const Lnast_nid& out_tup) {
  // Register exactly the body that lower_module walks: using another instance's
  // port symbols creates duplicate names and dangling clock / interface wires.
  const auto& body = *lowering_body(symbol);
  // `--compat=vcs` downgrades slang's `Redefinition` error to a warning, so a port declared TWICE
  // (the Xilinx GTHE4_CHANNEL stub lists some of its ports twice) reaches this loop as two
  // PortSymbols of one name. Like VCS, the first declaration is the port; the later ones name the
  // same signal and must not become a second IO of that name.
  absl::flat_hash_set<std::string_view> seen_port_names;
  for (const auto& p : body.getPortList()) {
    if (p->kind == SymbolKind::Port) {
      const auto& port = p->as<slang::ast::PortSymbol>();
      if (port.isNullPort) {
        continue;  // A trailing comma is an empty port, not a hardware signal.
      }
      if (!port.name.empty() && !seen_port_names.insert(port.name).second) {
        continue;
      }

      if (!port_direction_supported(port)) {
        emit_unsupported(port.location, "unsupported-inout-port",
                         std::string("port '") + std::string(port.name) + "' is inout/ref, which --reader slang cannot lower", kInoutHint);
        continue;
      }

      if (is_pair_port(port)) {
        emit_inout_pair(port, in_tup, out_tup);
        continue;
      }

      const auto& type = port.getType();
      const bool is_out = port_is_output(port);

      // Unpacked-array port `T arr[N-1:0]` -> flat packed [N*elem_bits-1:0] IO.
      // Yosys places the declaration's rightmost element in the packed bus LSB,
      // so element access must preserve the declared range direction (see
      // flat_port_read/write).
      bool is_flat_array = false;
      int io_bits = 0;
      bool io_signed = false;
      Mem_info flat_mi;
      if (!type.isIntegral() && !(type.isStruct() && bit_layout_type(type))) {
        const auto& ct = type.getCanonicalType();
        if (ct.kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
          const auto& arr = ct.as<slang::ast::FixedSizeUnpackedArrayType>();
          const auto& elem = arr.elementType.getCanonicalType();
          if (elem.isIntegral() && !elem.isUnpackedArray()) {
            auto ei = tinfo(elem);
            flat_mi.lower = arr.range.lower();
            flat_mi.upper = arr.range.upper();
            flat_mi.descending = arr.range.isDescending();
            flat_mi.elem_bits = ei.bits;
            flat_mi.elem_signed = ei.is_signed;
            flat_mi.size = arr.range.width();
            io_bits = ei.bits * static_cast<int>(flat_mi.size);
            io_signed = false;  // flattened bus is just bits
            is_flat_array = true;
          }
        }
        if (!is_flat_array) {
          emit_unsupported(port.location, "unsupported-port-type", std::string("port '") + std::string(port.name) + "' has a non-integral type");
          continue;
        }
      } else {
        auto ti = tinfo(type);
        io_bits = ti.bits;
        io_signed = ti.is_signed;
      }
      // M7: a qualifying packed-struct port becomes a TUPLE-typed io entry
      // (bundle) — per-field leaf ports after the SSA flatten, not a flat bus.
      const bool is_bundle = !is_flat_array && bundle_port_qualifies(port, module_name_of(symbol));
      // Provenance: a `[P-1:0]` dim naming a package param mints an imported
      // scalar alias (`pub type P_T = uN` in the package unit) the pyrope
      // re-emission prints as the port's type. A bundle port skips the alias
      // (its type slot is the field tuple, not a scalar width).
      std::optional<std::string> dim_alias;
      if (!is_flat_array && !is_bundle) {
        dim_alias = port_dim_alias(port, io_bits, io_signed);
      }

      // The inside-the-module symbol the body references.
      const auto* internal = port.internalSymbol;
      std::string var_name{port.name};
      {
        bool plain = !var_name.empty() && !std::isdigit(static_cast<unsigned char>(var_name.front()));
        for (const char c : var_name) {
          plain &= std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
        }
        if (!plain) {
          var_name = absl::StrCat("`", var_name, "`");  // escaped verilog identifier
        }
      }
      if (internal != nullptr) {
        sym_lname_.emplace(internal, var_name);
        used_names_.insert(var_name);
        declared_.insert(internal);  // io entries ARE the declaration
        if (is_out) {
          output_syms_.insert(internal);
          // A bundle output stays OUT of output_info_ — the whole-port X-poison
          // loop keys on it, and a bundle port gets per-FIELD poison instead.
          if (!is_bundle) {
            output_info_.insert(internal);
          }
        } else {
          input_syms_.insert(internal);
          if ((internal->name == "clk" || internal->name == "clock") && slang::ast::ValueSymbol::isKind(internal->kind)
              && internal->as<slang::ast::ValueSymbol>().getType().getBitWidth() <= 1) {
            ++clock_candidate_inputs_;
          }
        }
        if (is_flat_array) {
          flat_port_syms_.insert(internal);
          mem_info_.emplace(internal, flat_mi);
        }
        if (is_bundle) {
          Struct_info si;
          // Body accesses use the "hand-flattened twin" LEAF form (2-child
          // store/read on the dotted leaf name `port.field`) — the exact form
          // upass.ssa's port flatten rewrites tuple ops INTO. Emitting it
          // directly rides the normal (battle-tested) scalar SSA: the tuple-op
          // route versions top-level field stores but leaves if-arm stores on
          // the base name and binds reads to the FIRST version, which breaks
          // the Verilog always_comb idiom (poison + default + conditional
          // overrides + field RMW).
          si.is_tuple = false;
          si.fields = struct_port_fields(type);
          bundle_port_info_.emplace(internal, std::move(si));
        }
      }

      if (!is_flat_array && type.hasFixedRange() && !type.getFixedRange().isDescending()) {
        emit_warning(slang::SourceRange(port.location, port.location), "big-endian-port", "io",
                     std::string("port '") + std::string(port.name) + "' is big-endian; flipping IO (mind mix/match with other modules)");
      }

      auto& ln = *builder_.lnast;
      auto entry = ln.add_child(is_out ? out_tup : in_tup, Lnast_ntype::create_store());
      ln.set_pending_srcid(mint_loc(port.location));
      ln.add_child(entry, Lnast_node::create_ref(var_name));
      ln.add_child(entry, Lnast_node::create_const("nil"));  // no default value
      if (is_bundle) {
        // Tuple type slot: tuple_add of per-field store(ref field, nil,
        // prim_type_int) — node-for-node the prp2lnast emit_arg_type shape for
        // `p:(q:u8,r:u8)`, which upass.ssa flatten_assign turns into dotted
        // leaf io entries (`p.q`, `p.r`) in field order (first = MSB).
        auto tup = ln.add_child(entry, Lnast_ntype::create_tuple_add());
        for (const auto& f : struct_port_fields(port.getType())) {
          auto fentry = ln.add_child(tup, Lnast_ntype::create_store());
          ln.add_child(fentry, Lnast_node::create_ref(f.name));
          ln.add_child(fentry, Lnast_node::create_const("nil"));
          emit_prim_type_int(fentry, f.bits, f.is_signed);
        }
      } else {
        emit_prim_type_int(entry, io_bits, io_signed);
      }
      if (dim_alias) {
        ln.add_io_type_name(var_name, *dim_alias);
      }
      if (is_out) {
        // `@[]` landing-cycle opt-out: the form foreign Verilog modules, which
        // carry no timing markings, ingest as.
        auto st = ln.add_child(entry, Lnast_ntype::create_stages());
        ln.add_child(st, Lnast_node::create_const("nil"));
        ln.add_child(st, Lnast_node::create_const("nil"));
      }
      emit_drive_port(port, is_out ? out_tup : in_tup, entry, var_name);
      ln.set_pending_srcid(hhds::SourceId_invalid);
    } else if (p->kind == SymbolKind::InterfacePort) {
      emit_interface_io(p->as<slang::ast::InterfacePortSymbol>(), in_tup, out_tup);
    } else if (p->kind == SymbolKind::MultiPort) {
      emit_unsupported(p->location, "unsupported-multi-port", std::string("multi-port '") + std::string(p->name) + "' is not supported by --reader slang yet");
    } else {
      emit_unsupported(p->location, "unsupported-port-kind", std::string("port '") + std::string(p->name) + "' has an unsupported kind");
    }
  }

  // One extra output per signal a parent reads hierarchically (bind_xmr_exports drives it).
  if (auto it = xmr_exports_.find(&body); it != xmr_exports_.end()) {
    auto& ln = *builder_.lnast;
    for (const auto& rel : it->second) {
      const auto leaf = xmr_resolve_leaf(body, rel);
      const auto port = xmr_port(body, rel);
      if (!leaf || !leaf->type->isIntegral()) {
        emit_unsupported(symbol.location, "unsupported-hierarchical-reference",
                         "cannot export '" + rel + "' from module '" + std::string(symbol.getDefinition().name) + "' to its parent");
        continue;
      }
      auto ti = tinfo(*leaf->type);
      auto entry = ln.add_child(out_tup, Lnast_ntype::create_store());
      ln.add_child(entry, Lnast_node::create_ref(port));
      ln.add_child(entry, Lnast_node::create_const("nil"));
      emit_prim_type_int(entry, ti.bits, ti.is_signed);
      auto st = ln.add_child(entry, Lnast_ntype::create_stages());
      ln.add_child(st, Lnast_node::create_const("nil"));
      ln.add_child(st, Lnast_node::create_const("nil"));
      used_names_.insert(port);
    }
  }
}

void Slang_context::emit_local_param_consts(const slang::ast::Scope& body) {
  std::vector<std::string> generics;
  std::vector<std::string> defaults;
  for (const auto& member : body.members()) {
    if (member.kind != slang::ast::SymbolKind::Parameter) {
      continue;
    }
    const auto& ps = member.as<slang::ast::ParameterSymbol>();
    if (owning_package(ps) != nullptr) {
      continue;  // package params ride `pkg.NAME`
    }
    const auto& cv = ps.getValue();
    if (!cv.isInteger() && !cv.isString()) {
      continue;
    }
    std::string name(ps.name);
    const bool plain = !name.empty() && !std::isdigit(static_cast<unsigned char>(name.front()))
                       && std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; });
    if (!plain || used_names_.count(name) != 0u) {
      continue;  // colliding / exotic name — keep folding this param
    }
    // True reserved spellings use the existing body-constant path. The
    // writer can still quote ordinary case-sensitive names such as STEP.
    if (!ps.isLocalParam() && !livehd::is_pyrope_reserved_ident(name)) {
      // Slang has already elaborated this specialization. Its defaults must
      // be the bound values, including instance overrides, not the original
      // declaration's initializer. Keep the same generic metadata as Pyrope;
      // this body is concrete, so it does not need the deferred-template flag.
      generics.push_back(name);
      defaults.push_back(cv.isString() ? Dlop::from_string(cv.str())->to_pyrope() : const_text(cv.integer()));
    }
    if (!options_.preserve_param_provenance) {
      continue;  // Graph flows keep the bound metadata but fold body references.
    }
    if (cv.isString()) {
      used_names_.insert(name);
      continue;  // Slang consumes string expressions during elaboration.
    }
    // A single store, no declare: the prp_writer's single-store path renders
    // it in place as `const NAME = <rhs>`. The initializer lowers through the
    // NORMAL machinery, so a pkg-referencing defining expression stays
    // symbolic (`const THRESH = lpkg.BASE * 2`) and anything else folds; an
    // unread param is dropped by the writer's dead-signal elimination.
    std::string value = const_text(cv.integer());
    if (const auto* init = ps.getInitializer(); init != nullptr && ps.isLocalParam()) {
      value = lower_rvalue(*init);
    }
    // A symbolic initializer can lower to a BOOLEAN (`localparam WITH_PCPI =
    // ENABLE_PCPI || ENABLE_MUL`), and Pyrope keeps bool and int distinct: the
    // const IS boolean-typed, so every later read must use it directly, never
    // re-`!= 0` it against an integer. Without the mark, booleanize() compares a
    // boolean const to `0` and typecheck/constprop hard-error
    // ("comparison mixes a bool with an int/string") -- which took the picorv32
    // v2prp flow from exit 0 to a failed compile, since picorv32.v builds
    // WITH_PCPI exactly this way.
    const bool value_is_bool = is_bool_value(value);
    builder_.create_assign_stmts(name, value);
    if (value_is_bool) {
      mark_bool(name);
    }
    local_param_lname_.emplace(&member, name);
    used_names_.insert(name);
  }
  builder_.lnast->set_generics(std::move(generics));
  builder_.lnast->set_generic_defaults(std::move(defaults));
}

std::optional<std::string> Slang_context::port_dim_alias(const slang::ast::PortSymbol& port, int bits, bool is_signed) {
  if (!options_.preserve_param_provenance || is_signed || bits <= 1 || port.internalSymbol == nullptr) {
    return std::nullopt;  // signed dims would need an sN alias face — rare, deferred
  }
  const auto* vs = port.internalSymbol->as_if<slang::ast::ValueSymbol>();
  if (vs == nullptr) {
    return std::nullopt;
  }
  const auto* tsx = vs->getDeclaredType() != nullptr ? vs->getDeclaredType()->getTypeSyntax() : nullptr;
  if (tsx == nullptr) {
    return std::nullopt;
  }
  // `logic [P-1:0] x` is an IntegerTypeSyntax; a bare `input [P-1:0] x` is an
  // ImplicitTypeSyntax — both carry the packed dimensions.
  const slang::syntax::SyntaxNode* dim_node = nullptr;
  if (const auto* its = tsx->as_if<slang::syntax::IntegerTypeSyntax>(); its != nullptr && its->dimensions.size() == 1) {
    dim_node = its->dimensions[0];
  } else if (const auto* imp = tsx->as_if<slang::syntax::ImplicitTypeSyntax>(); imp != nullptr && imp->dimensions.size() == 1) {
    dim_node = imp->dimensions[0];
  }
  if (dim_node == nullptr) {
    return std::nullopt;
  }
  std::string dim;
  for (const char c : dim_node->toString()) {  // source text, e.g. "[VPU_FCMD_SZ-1:0]"
    if (!std::isspace(static_cast<unsigned char>(c))) {
      dim += c;
    }
  }
  // `[<ident>-1:0]` — anything else (expressions, non-zero lsb) keeps the uN
  if (dim.size() < 7 || dim.front() != '[' || !dim.ends_with("-1:0]")) {
    return std::nullopt;
  }
  const std::string ident = dim.substr(1, dim.size() - 6);
  if (ident.empty() || std::isdigit(static_cast<unsigned char>(ident.front()))
      || !std::all_of(ident.begin(), ident.end(), [](unsigned char c) { return std::isalnum(c) != 0 || c == '_'; })) {
    return std::nullopt;
  }
  const auto* scope = port.internalSymbol->getParentScope();
  if (scope == nullptr) {
    return std::nullopt;
  }
  const auto* psym = slang::ast::Lookup::unqualified(*scope, ident);
  if (psym == nullptr || psym->kind != slang::ast::SymbolKind::Parameter) {
    return std::nullopt;
  }
  const auto* pkg = owning_package(*psym);
  const auto* cv = package_const_value(*psym);
  if (pkg == nullptr || cv == nullptr || !cv->isInteger()) {
    return std::nullopt;
  }
  auto v = cv->integer().as<int64_t>();
  if (!v || *v != bits) {
    return std::nullopt;  // the dim doesn't (or no longer) equal the port width — fold
  }
  std::string pkg_name(pkg->name);
  std::string alias = ident + "_T";
  // .first is the alias's MAX (its min is 0 — these are always `uN` port dims),
  // .second its `uN` print text. The max is emitted as the declare's
  // prim_type_int bound, which is where every consumer reads the range from; it
  // is never packed into a single "MAX|MIN" string.
  referenced_pkg_types_[pkg_name][alias] = {mask_text(bits), absl::StrCat("U", bits)};
  // the driving param itself also exports (`pub comptime const SEL_W = 4`
  // next to `pub type SEL_W_T = u4`) — width provenance reads best in pairs
  referenced_pkg_params_[pkg_name][ident] = const_text(cv->integer());
  referenced_pkg_syms_[pkg_name] = pkg;
  builder_.lnast->add_imported_package(pkg_name);
  return absl::StrCat(pkg_name, ".", alias);
}

// Pass 1 of the module conversion: classify processes and decide which
// variables are clocked state (reg_syms_). A variable is state when an
// edge-sensitive process writes it. Blocking writes use a process-local value
// before committing state, while loop-control assignments remain compile-time.
// Recurses into generate blocks: an `always_ff` inside a generate-for writing
// a module-scope array (`buffer_pc[buffer] <= f0_pc`) must classify that array
// as a reg BEFORE the declares run, or a comb read declares it `mut` first.
void Slang_context::collect_state_vars(const slang::ast::Scope& body) {
  // Note what a driver other than a clocked or latch process writes. A
  // CONCATENATED lvalue (`assign {a, q[0]} = …`) drives each lane, and
  // lhs_base_symbol answers nullptr for the concat itself, so walk the lanes.
  const auto note_comb_target = [this](const auto& self, const slang::ast::Expression& e, const slang::ast::Symbol& driver) -> void {
    if (e.kind == ExpressionKind::Concatenation) {
      for (const auto* op : e.as<slang::ast::ConcatenationExpression>().operands()) {
        self(self, *op, driver);
      }
    } else if (e.kind == ExpressionKind::SimpleAssignmentPattern) {
      for (const auto* op : e.as<slang::ast::SimpleAssignmentPatternExpression>().elements()) {
        self(self, slang_release::output_target(*op), driver);
      }
    } else if (e.kind == ExpressionKind::Conversion) {
      self(self, e.as<slang::ast::ConversionExpression>().operand(), driver);
    } else if (const auto* sym = lhs_base_symbol(e)) {
      if (auto& writers = comb_writers_[sym]; writers.empty() || writers.back() != &driver) {
        writers.push_back(&driver);
      }
    }
  };
  // `assign s[0] = '0;`: one whole entry of an array holds a constant.
  const auto constant_entry = [&](const slang::ast::AssignmentExpression& assign) {
    const auto* at = &assign.left();
    if (at->type->getCanonicalType().isUnpackedArray()) {
      return false;
    }
    while (at->kind == ExpressionKind::ElementSelect && at->as<slang::ast::ElementSelectExpression>().value().type->getCanonicalType().isUnpackedArray()) {
      const auto& select = at->as<slang::ast::ElementSelectExpression>();
      if (!try_eval_int(select.selector())) {
        return false;
      }
      at = &select.value();
    }
    if (at == &assign.left() || at->kind != ExpressionKind::NamedValue) {
      return false;
    }
    const auto value = try_eval(assign.right());
    return value && value->isInteger() && !value->integer().hasUnknown();
  };
  for (const auto& member : body.members()) {
    if (member.kind == SymbolKind::ContinuousAssign) {
      const auto& asg = member.as<slang::ast::ContinuousAssignSymbol>().getAssignment();
      if (asg.kind == ExpressionKind::Assignment) {
        const auto& assign = asg.as<slang::ast::AssignmentExpression>();
        if (constant_entry(assign)) {
          constant_entries_.insert(&member);
        }
        note_comb_target(note_comb_target, assign.left(), member);
      }
      continue;
    }
    if (visit_generate_scope(member, [this](const slang::ast::Scope& s) { collect_state_vars(s); })) {
      continue;
    }
    if (member.kind == SymbolKind::InstanceArray) {
      collect_state_vars(member.as<slang::ast::InstanceArraySymbol>());
      continue;
    }
    if (member.kind == SymbolKind::Instance) {
      for (const auto* conn : member.as<slang::ast::InstanceSymbol>().getPortConnections()) {
        if (const auto* expr = conn->getExpression();
            expr != nullptr && conn->port.kind == SymbolKind::Port && port_is_output(conn->port.as<slang::ast::PortSymbol>())) {
          note_comb_target(note_comb_target, slang_release::output_target(*expr), member);
        }
      }
      continue;
    }
    if (member.kind == SymbolKind::PrimitiveInstance) {
      const auto& gate = member.as<slang::ast::PrimitiveInstanceSymbol>();
      const auto ports = gate.getPortConnections();
      for (size_t i = 0; i < slang_release::gate_outputs(gate).value_or(0); ++i) {
        note_comb_target(note_comb_target, slang_release::output_target(*ports[i]), member);
      }
      continue;
    }
    if (member.kind != SymbolKind::ProceduralBlock) {
      continue;
    }
    const auto& pbs = member.as<slang::ast::ProceduralBlockSymbol>();

    const bool is_edge = edge_trigger_count(pbs) > 0;
    // Latch state: an `always_latch`, or a level-sensitive (non-edge) `always`
    // whose body uses nonblocking `<=` (the inferred-latch idiom, e.g.
    // prim_clk_gate's `always @(clk_i or ...) if (!clk_i) en_latch <= ...`).
    // Such vars become Ntype_op::Latch in tolg (din = cond?d:q, enable = cond);
    // their `<=` writes are collected below. A non-edge `always` with only
    // blocking `=` writes is plain comb (no nonblocking syms → nothing added).
    const bool is_latch_block
        = pbs.procedureKind == slang::ast::ProceduralBlockKind::AlwaysLatch || (!is_edge && pbs.procedureKind == slang::ast::ProceduralBlockKind::Always);
    const bool is_comb = pbs.procedureKind == slang::ast::ProceduralBlockKind::AlwaysComb;
    if (!is_edge && !is_latch_block && !is_comb) {
      continue;
    }

    Write_collector wc;
    wc.skip_loop_controls = is_edge || is_comb;
    wc.private_counters = is_edge ? &elaboration_counters_ : nullptr;
    // Only THIS consumer gets the reachability filter: it is the one that mints
    // reg/latch state, so a dead arm's writes here become real hardware.
    wc.decided = [this](const slang::ast::ConditionalStatement& s) { return const_cond_value(s); };
    wc.decided_case = [this](const slang::ast::CaseStatement& branch) { return known_case_arm(branch); };
    pbs.getBody().visit(wc);
    // Automatic locals are recreated on every process activation. A blocking
    // assignment in a clocked block makes them scratch values, not flops or
    // memories that survive to the next edge.
    absl::erase_if(wc.blocking, [](const auto* sym) {
      return sym->kind == SymbolKind::Variable && sym->template as<slang::ast::VariableSymbol>().lifetime == slang::ast::VariableLifetime::Automatic;
    });
    if (is_comb) {
      wc.nonblocking.insert(wc.blocking.begin(), wc.blocking.end());
      for (const auto* sym : wc.nonblocking) {
        comb_writers_[sym].push_back(&pbs);
      }
      continue;
    }
    if (is_latch_block) {
      auto written = wc.nonblocking;
      written.insert(wc.blocking.begin(), wc.blocking.end());
      for (const auto* sym : written) {
        ++latch_writer_count_[sym];
      }
    }
    if (is_edge) {
      struct Edge_controls : slang::ast::ASTVisitor<Edge_controls, slang::ast::VisitFlags::AllGood> {
        absl::flat_hash_set<const slang::ast::Symbol*>& controls;
        bool member_edge = false;
        explicit Edge_controls(absl::flat_hash_set<const slang::ast::Symbol*>& c) : controls(c) {}
        void handle(const slang::ast::SignalEventControl& event) {
          if (event.edge == slang::ast::EdgeKind::None) {
            return;
          }
          const auto* e = &event.expr;
          while (e->kind == ExpressionKind::Conversion) {
            e = &e->as<slang::ast::ConversionExpression>().operand();
          }
          if (e->kind == ExpressionKind::NamedValue) {
            controls.insert(&e->as<slang::ast::NamedValueExpression>().symbol);
          } else if (e->kind == ExpressionKind::MemberAccess) {
            member_edge = true;
          }
        }
      } controls(edge_control_syms_);
      pbs.getBody().visit(controls);
      auto written = wc.nonblocking;
      written.insert(wc.blocking.begin(), wc.blocking.end());
      for (const auto* sym : written) {
        state_writers_[sym].push_back(&pbs);
      }
      blocking_state_syms_.insert(wc.blocking.begin(), wc.blocking.end());
      // Elaborated generate indices are constants, but each replica still
      // owns a different clock. Classify before any register is declared.
      // A RESET rung may also be spelled as a bit-select (`@(posedge clk or
      // negedge rst_n_vec[i])`); that says nothing about the clock domain, so
      // skip reset-named triggers — the same token test the async-reset peel
      // and the demotion gate use. Counting them would bit-blast every
      // register of an ordinary single-clock process.
      std::function<bool(const slang::ast::TimingControl&)> has_selected_edge = [&](const slang::ast::TimingControl& tc) {
        if (tc.kind == slang::ast::TimingControlKind::EventList) {
          for (const auto* event : tc.as<slang::ast::EventListControl>().events) {
            if (has_selected_edge(*event)) {
              return true;
            }
          }
        } else if (tc.kind == slang::ast::TimingControlKind::SignalEvent) {
          const auto* expr = &tc.as<slang::ast::SignalEventControl>().expr;
          while (expr->kind == ExpressionKind::Conversion) {
            expr = &expr->as<slang::ast::ConversionExpression>().operand();
          }
          if (expr->kind != ExpressionKind::ElementSelect) {
            return false;
          }
          const auto& sel = expr->as<slang::ast::ElementSelectExpression>().value();
          return sel.kind != ExpressionKind::NamedValue || !str_tools::is_reset_like_name(sel.as<slang::ast::NamedValueExpression>().symbol.name);
        }
        return false;
      };
      if (has_selected_edge(pbs.getBody().as<slang::ast::TimedStatement>().timing)) {
        for (const auto* sym : written) {
          const auto& type = sym->getType().getCanonicalType();
          if (type.isIntegral() && !type.isStruct() && !type.isUnion() && type.getBitWidth() > 1) {
            bit_regs_.try_emplace(sym);
          }
        }
      }
      // Different fields of a packed register can have their own asynchronous
      // controls (e.g. warm and hard reset members of an interface struct).
      if (controls.member_edge) {
        for (const auto* sym : written) {
          if ((sym->getType().isStruct() && sym->getType().isIntegral()) && sym->getType().getBitWidth() > 1) {
            bit_regs_.try_emplace(sym);
          }
        }
      }
      for (const auto* sym : written) {
        if (sym->getType().getCanonicalType().isUnpackedArray()) {
          ++array_writer_count_[sym];
        }
      }
      for (const auto* sym : wc.blocking) {
        if (sym->getType().getCanonicalType().isIntegral() || sym->getType().getCanonicalType().isUnpackedArray() || held_as_bits(*sym)) {
          reg_syms_.insert(sym);
        }
      }
    }
    // A level-sensitive `always @(*)` whose nonblocking writes reach every
    // output on every path (the Migen/LiteX shape `x <= 0; if (c) x <= y;`, or a
    // case with a default) holds no value: it is combinational logic, exactly as
    // yosys' proc pass decides (completeness, not the `<=` spelling, makes a
    // latch). Only an incomplete path is the M1 latch idiom. Conservative: a
    // block that also writes the symbol with `=`, never writes all of it on
    // every path (only `q[0] <= d`), or reads a symbol it writes with `<=`
    // (where the nonblocking old-value read and the settled value differ),
    // keeps the latch classification. `always_latch` is a latch by declaration.
    absl::flat_hash_set<const slang::ast::ValueSymbol*> comb_nonblocking;
    if (is_latch_block && pbs.procedureKind == slang::ast::ProceduralBlockKind::Always && !wc.nonblocking.empty()) {
      absl::flat_hash_set<const slang::ast::ValueSymbol*> definite;
      definite_blocking_writes(
          pbs.getBody(), definite, [this](const auto& c) { return case_is_exhaustive(c); },
          /*strict=*/false,
          /*nonblocking=*/true);
      // The Migen/LiteX per-bit form `x <= 0; x[0] <= a; x[1] <= b;` is complete because a WHOLE
      // default write dominates every path; partial writes alone leave the other bits holding.
      absl::flat_hash_set<const slang::ast::ValueSymbol*> definite_whole;
      definite_blocking_writes(
          pbs.getBody(), definite_whole, [this](const auto& c) { return case_is_exhaustive(c); },
          /*strict=*/false,
          /*nonblocking=*/true,
          /*whole_only=*/true);
      Read_collector rc;
      pbs.getBody().visit(rc);
      for (const auto* sym : wc.nonblocking) {
        if (definite.contains(sym) && definite_whole.contains(sym) && !wc.blocking.contains(sym) && !rc.reads.contains(sym)) {
          comb_nonblocking.insert(sym);
        }
      }
    }
    for (const auto* sym : wc.nonblocking) {
      if (comb_nonblocking.contains(sym)) {
        comb_writers_[sym].push_back(&pbs);
        continue;
      }
      reg_syms_.insert(sym);
      if (is_latch_block) {
        latch_syms_.insert(sym);
        latch_procs_.insert(&pbs);
        state_writers_[sym].push_back(&pbs);
      }
    }
    // INFERRED LATCH from a BLOCKING write. A level-sensitive process
    // that leaves a variable unwritten on some path is a latch, not comb — the
    // textbook `always @(*) if (en) q = d;`. Before this, such a block was
    // classified as pure combinational logic and emitted `q = en ? d : X`, so the
    // hold path vanished: inou/prp/tests/equiv/latch_enable_hold.v round-tripped
    // into a stateless `comb`, and the reverse LEC only passed because the shared
    // encoder happened to refuse the reference side's Latch cell.
    //
    // Restricted to a level-sensitive `always` / `always_latch`. `always_comb` is
    // deliberately excluded: an incomplete assignment there is a LANGUAGE error
    // (IEEE 1800 requires it to be combinational), so quietly inserting state
    // would hide a source bug rather than model hardware.
    //
    // It holds nothing when every path writes each bit that some path writes.
    // Where the paths are not known (a loop with a runtime bound), a write in
    // it counts as definite.
    if (is_latch_block && !wc.blocking.empty()) {
      const auto& writes = drive_map(pbs);
      absl::flat_hash_set<const slang::ast::ValueSymbol*> definite;
      if (std::ranges::any_of(wc.blocking, [&](const auto* sym) {
            const auto it = writes.find(sym);
            return it != writes.end() && it->second.vague;
          })) {
        definite_blocking_writes(pbs.getBody(), definite, [this](const auto& c) { return case_is_exhaustive(c); });
      }
      std::vector<const slang::ast::ValueSymbol*> partial;
      for (const auto* sym : emit_ordered(wc.blocking)) {
        const auto it = writes.find(sym);
        if (elaboration_counters_.contains(sym) || it == writes.end()) {
          continue;  // consumed only during unrolling, or written nowhere
        }
        const auto written = it->second.written();
        if (written.empty()) {
          continue;
        }
        if (it->second.always.covers(written) || (it->second.vague && definite.contains(sym))) {
          comb_writers_[sym].push_back(&pbs);
          continue;
        }
        if (pbs.procedureKind == slang::ast::ProceduralBlockKind::Always && !wc.nonblocking.contains(sym)) {
          partial.push_back(sym);
          continue;
        }
        note_latch_writer(*sym, pbs, !wc.nonblocking.contains(sym));
      }
      const auto stateless = stateless_writes(pbs, partial);
      for (const auto* sym : partial) {
        const auto& bits = writes.at(sym);
        if (stateless.contains(sym)) {
          comb_writers_[sym].push_back(&pbs);
        } else if (bits.always.covers(bits.fixed)) {
          roaming_writers_.emplace_back(sym, &pbs);
        } else {
          note_latch_writer(*sym, pbs, true);
        }
      }
    }
  }
}

void Slang_context::note_latch_writer(const slang::ast::ValueSymbol& sym, const slang::ast::ProceduralBlockSymbol& pbs, bool is_new) {
  reg_syms_.insert(&sym);
  latch_syms_.insert(&sym);
  latch_procs_.insert(&pbs);
  if (is_new) {
    state_writers_[&sym].push_back(&pbs);
  }
}

// Processes that write every bit on every path except where a runtime position may reach: `s[1:0] = d; if (!a[1]) s[a] = e;`.
// Bits that other drivers own are none of theirs; when nothing else is left, they hold nothing.
void Slang_context::settle_roaming_writers() {
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Bit_ranges> driven;
  for (const auto& [sym, pbs] : roaming_writers_) {
    driven[sym].add(drive_bits(*pbs, *sym).always);
  }
  for (auto& [sym, bits] : driven) {
    const auto add = [&](const auto& writers) {
      if (const auto it = writers.find(sym); it != writers.end()) {
        for (const auto* driver : it->second) {
          bits.add(drive_bits(*driver, *sym).fixed);
        }
      }
    };
    add(comb_writers_);
    add(state_writers_);
  }
  for (const auto& [sym, pbs] : roaming_writers_) {
    if (driven[sym].covers(drive_bits(*pbs, *sym).moving)) {
      comb_writers_[sym].push_back(pbs);
    } else {
      note_latch_writer(*sym, *pbs, true);
    }
  }
  roaming_writers_.clear();
}

// A temporary that some path of an `always @*` leaves unwritten: every read of it follows a write in the same process, so
// what it holds is never seen.
void Slang_context::drop_unread_latches() {
  for (const auto* sym : emit_ordered(latch_syms_)) {
    const auto& vs = sym->as<slang::ast::ValueSymbol>();
    const auto writers = state_writers_.at(sym);
    if (std::ranges::any_of(writers, [&](const auto* pbs) { return edge_trigger_count(*pbs) > 0 || drive_bits(*pbs, vs).delayed; }) || state_is_read(vs)) {
      continue;
    }
    comb_writers_[sym].insert(comb_writers_[sym].end(), writers.begin(), writers.end());
    state_writers_.erase(sym);
    latch_syms_.erase(sym);
    reg_syms_.erase(sym);
    unread_latches_.insert(sym);
  }
}

bool Slang_context::lower_module(const slang::ast::InstanceSymbol& symbol) {
  const auto* body = lowering_body(symbol);

  if (auto it = lowered_.find(body); it != lowered_.end()) {
    return it->second != nullptr;  // already done (or already failed)
  }

  if (!symbol.isModule()) {
    emit_unsupported(symbol.location, "unsupported-instance-kind", std::string("'") + std::string(symbol.name) + "' is not a module (programs unsupported)");
    return false;
  }

  lowered_.emplace(body, nullptr);  // breaks recursion; reinserted at the end

  auto unit_name = module_name_of(symbol);

  // Fresh per-module state; the enclosing module's (a submodule definition
  // lowers recursively from its first instantiation site) comes back on every
  // exit path.
  const Module_state_scope module_scope(this);
  // Unpacked arrays indexed by a NON-constant selector somewhere in the module.
  // A comb plain-vector array that is NEVER runtime-indexed is safe to flatten
  // to a packed bus (constant element offsets, set_mask composition); a
  // runtime-indexed one must stay a memory (dynamic-shift flattening mismatches
  // — see the `tuplish` regression). A pre-pass below fills it and the array
  // pre-declare is its only reader, both before lower_members, so it is a plain
  // local rather than per-module state.
  absl::flat_hash_set<const slang::ast::Symbol*> runtime_indexed_arrays;
  // A loop can lower before any driver/process re-arms the budget (a localparam
  // initializer calling a function with a loop), so start every module full.
  unroll_budget_ = options_.unroll_limit;

  body_ = body;
  eval_ctx_.emplace(body->asSymbol(), slang::ast::EvalFlags::CacheResults);
  bind_const_variables(*body);

  builder_.lnast = std::make_shared<Lnast>(unit_name);
  builder_.lnast->set_lambda_kind("mod");
  builder_.lnast->set_verilog_origin(true);  // Verilog flops are state, not pyrope feedforward stages
  auto root_nid = builder_.lnast->set_root(Lnast_ntype::create_top());
  builder_.lnast->set_srcid(root_nid, mint_loc(symbol.location));
  auto io_nid = builder_.lnast->add_child(root_nid, Lnast_ntype::create_io());
  auto in_tup = builder_.lnast->add_child(io_nid, Lnast_ntype::create_tuple_add());
  auto out_tup = builder_.lnast->add_child(io_nid, Lnast_ntype::create_tuple_add());
  builder_.idx_stmts = builder_.lnast->add_child(root_nid, Lnast_ntype::create_stmts());
  emit_synth_marker(synth_attributes(body->getCompilation().getAttributes(body->getDefinition()), 1));
  rel_ = &release_info(*body);
  note_release_ports();

  // Port-vector SROA is body-profitable and internal-only. The port symbols
  // belong to the canonical body, exactly like emit_module_io's registrations.
  // Record the decision under the specialized unit name before emitting IO so
  // the definition and all recursive instance sites agree.
  Array_index_collector array_indices;
  body->visit(array_indices);
  if (!top_defs_.contains(std::string(symbol.getDefinition().name))) {
    absl::flat_hash_set<const slang::ast::ValueSymbol*> port_symbols;
    absl::flat_hash_map<const slang::ast::ValueSymbol*, std::string> port_names;
    for (const auto* p : body->getPortList()) {
      if (p->kind != slang::ast::SymbolKind::Port) {
        continue;
      }
      const auto& port = p->as<slang::ast::PortSymbol>();
      if (port.internalSymbol == nullptr) {
        continue;
      }
      if (const auto* value = port.internalSymbol->as_if<slang::ast::ValueSymbol>()) {
        port_symbols.insert(value);
        port_names.emplace(value, std::string(port.name));
      }
    }
    Packed_vector_port_collector pvc;
    pvc.ports = &port_symbols;
    pvc.loop_vars = &array_indices.loop_vars;
    body->visit(pvc);
    for (const auto& [port, use] : pvc.info) {
      if (use.static_selects < 2 || use.dynamic_select) {
        continue;
      }
      if (const auto it = port_names.find(port); it != port_names.end()) {
        vector_bundle_ports_.insert(absl::StrCat(unit_name, "\x1f", it->second));
      }
    }
  }

  emit_module_io(symbol, in_tup, out_tup);
  prepare_interfaces(*body);
  // compile.slang.blackbox_attribute: a `(* blackbox *)` module (a hard macro or vendor primitive stub: Yosys'
  // own convention for "this is the interface, the body lives elsewhere") is its ports only. Lowering its
  // empty body would turn every output into an unknown constant; flag the unit so tolg declares the
  // interface and builds no body.
  for (const auto* attr :
       options_.blackbox_attribute ? body->getCompilation().getAttributes(body->getDefinition()) : std::span<const slang::ast::AttributeSymbol* const>{}) {
    if (attr->name == "blackbox") {
      builder_.lnast->set_blackbox(true);
      if (module_failed_) {
        return false;
      }
      lowered_[body] = builder_.lnast;
      ordered_lnasts_.push_back(builder_.lnast);
      return true;
    }
  }
  prepare_plusargs(*body);
  // Every classification pre-scan runs BEFORE the first expression lowers:
  // is_scalar_struct_var memoizes over the port/reg sets and struct_use_.
  Loop_control_usage loop_usage;
  body->visit(loop_usage);
  for (const auto* counter : loop_usage.counters) {
    if (!loop_usage.observed.contains(counter) && !output_syms_.contains(counter) && !input_syms_.contains(counter)) {
      elaboration_counters_.insert(counter);
    }
  }
  collect_state_vars(*body);
  settle_roaming_writers();
  drop_unread_latches();
  collect_struct_pattern_assigns(*body);
  {
    Struct_use_collector suc;
    suc.out = &struct_use_;
    body->visit(suc);
  }
  emit_local_param_consts(*body);
  // Packed arrays written through a whole-array RANGE select (`arr[2:1] <= v`).
  // Only the FLAT bus representation lowers that write correctly (set_mask
  // composes it), so these must stay out of the packed-2D memory classifier
  // below -- see Array_range_write_collector.
  absl::flat_hash_set<const slang::ast::ValueSymbol*> array_range_written;
  {
    absl::flat_hash_map<const slang::ast::ValueSymbol*, int> array_whole_assigned;
    absl::flat_hash_set<const slang::ast::ValueSymbol*> array_part_written;
    Array_range_write_collector rwc;
    rwc.range_written = &array_range_written;
    rwc.whole_assigned = &array_whole_assigned;
    rwc.part_written = &array_part_written;
    body->visit(rwc);
    // A NET INITIALIZER (`wire [N-1:0][W-1:0] x = {lane, lane, …};` — how
    // firtool spells every combinational lane table) is bound by slang's
    // bindRValue and is NEVER wrapped in an AssignmentExpression, so the
    // visitor above cannot see it and the array looks undriven. lower_members
    // already models it as its own driver kind (SymbolKind::Net +
    // getInitializer(), separate from ContinuousAssign) — seed the same
    // candidacy here, or `wire x = {…}` and `assign x = {…}` classify
    // differently for no reason and the Type-C repair below silently never
    // reaches the initializer spelling.
    std::function<void(const slang::ast::Scope&)> seed_net_init_arrays = [&](const slang::ast::Scope& sc) {
      for (const auto& member : sc.members()) {
        if (visit_generate_scope(member, seed_net_init_arrays)) {
          continue;
        }
        if (member.kind != SymbolKind::Net) {
          continue;  // a VARIABLE initializer is a time-0 value, not a driver
        }
        const auto& ns = member.as<slang::ast::ValueSymbol>();
        if (ns.getInitializer() != nullptr && Array_range_write_collector::is_candidate(ns)) {
          ++array_whole_assigned[&ns];
        }
      }
    };
    seed_net_init_arrays(*body);
    Driver_read_cache driver_read_cache;
    // TYPE-C SELF-REFERENCE. A packed-array net whose own whole-array driver
    // reads one of its OWN elements (`assign vec = '{vec[0] ^ a, b}`) is
    // acyclic at BIT level -- substituting the sibling lane's driver resolves
    // it -- but it is a false cycle at word level. Declared as an ordinary
    // `mut`, the sibling read binds to the net's POISON init instead of to the
    // sibling's driver, which is a silent miscompile (measured on
    // inou/prp/tests/equiv/array_selfref.v: `z = a_1 ^ ?` instead of
    // `z = a_0 ^ a_1`).
    //
    // Packed-array SROA used to fix this by splitting the array into
    // per-element WIRE leaves. It does not need to: declaring the net as a
    // Pyrope `wire` hands it to graph/split_selfref's
    // split_packed_selfref_wire, which upass/tolg calls at wire binding and
    // which dissolves exactly this shape. Same repair, owned by the pass that
    // already owns packed self-reference, and with no per-element leaves and
    // no provenance attributes to carry afterwards.
    for (const auto& [sym, whole_drivers] : array_whole_assigned) {
      if (reg_syms_.contains(sym) || input_syms_.contains(sym) || output_syms_.contains(sym)) {
        continue;  // ports are flat; a clocked array is state, not a net
      }
      if (whole_drivers != 1) {
        // More than one whole-array driver (two continuous assigns, or a
        // conditional procedural rewrite): `whole_net_driver` below reports only
        // the FIRST, so a `wire` promotion would bind the net to that one and
        // lose the rest. Keep it a `mut`.
        continue;
      }
      if (array_part_written.contains(sym)) {
        // A whole-array driver PLUS an element / partial write is more than one
        // driver, and a Pyrope `wire` is single-driver by contract: promoting
        // this net would trade the false word-level cycle for a dropped write.
        // The old SROA gate refused the same shape (`!in.elem_written`).
        continue;
      }
      const auto* drv = whole_net_driver(*sym);
      if (drv == nullptr) {
        continue;
      }
      absl::flat_hash_set<const slang::ast::ValueSymbol*> visiting;
      if (driver_reads_target(*drv, *sym, visiting, driver_read_cache, 0)) {
        wire_syms_.insert(sym);
      }
    }

    // TYPE-C SELF-REFERENCE, one dimension down: a plain packed-VECTOR net
    // whose single whole-net driver reads its OWN bits —
    //     wire [3:0] t;  assign t = {t[2], t[1], t[0], a[0]};
    // — is the same false cycle as the packed-ARRAY case above. It is acyclic
    // BIT by bit, so the value is perfectly well defined (`t` settles at
    // `{4{a[0]}}`, confirmed against iverilog), but declared as an ordinary
    // `mut` every sibling-bit read binds to the net's `0sb?` POISON init and
    // only the one lane with a non-self operand survives. That is a SILENT
    // MISCOMPILE of legal Verilog: lhd emitted `y = {1'b?,1'b?,1'b?,a[0]}`,
    // exit 0, no diagnostic.
    //
    // It matters well beyond a toy: this is the shape firtool emits for every
    // bit-sliced AES/SM4 S-box in xiangshan, and it is why `lhd lec` with
    // `formal.solver=lgyosys` REFUTED BlockCipherModule / CryptoModule while
    // cvc5 PROVED them — cvc5 is free to choose the implementation's X, so it
    // cannot see a lowering that only lost DEFINEDNESS.
    //
    // Same repair as the array form: declaring the net a Pyrope `wire` hands it
    // to graph/split_selfref's split_packed_selfref_wire at wire binding, which
    // dissolves exactly this shape. Gated identically — one whole-net driver,
    // no partial writes — because a Pyrope `wire` is single-driver by contract.
    std::function<void(const slang::ast::Scope&)> seed_selfref_vector_nets = [&](const slang::ast::Scope& sc) {
      for (const auto& member : sc.members()) {
        if (visit_generate_scope(member, seed_selfref_vector_nets)) {
          continue;
        }
        if (member.kind != SymbolKind::Net) {
          continue;  // a VARIABLE cannot carry a continuous self-reference
        }
        const auto& ns = member.as<slang::ast::ValueSymbol>();
        if (Array_range_write_collector::is_candidate(ns)) {
          continue;  // real 2-D array — the loop above owns it
        }
        if (reg_syms_.contains(&ns) || input_syms_.contains(&ns) || output_syms_.contains(&ns)) {
          continue;
        }
        if (wire_syms_.contains(&ns)) {
          continue;  // already promoted by the cycle classifier
        }
        const auto& ct = ns.getType().getCanonicalType();
        if (!ct.isIntegral() || ct.isStruct()) {
          continue;  // structs have their own per-field split
        }
        const auto census = net_driver_census(ns, net_census_cache_);
        if (census.whole != 1 || census.part) {
          continue;
        }
        const auto* vdrv = whole_net_driver(ns);
        if (vdrv == nullptr) {
          continue;
        }
        absl::flat_hash_set<const slang::ast::ValueSymbol*> vvisiting;
        if (driver_reads_target(*vdrv, ns, vvisiting, driver_read_cache, 0)) {
          wire_syms_.insert(&ns);
        }
      }
    };
    seed_selfref_vector_nets(*body);
  }
  // Harvest declaration initializers and `initial begin ... end` power-on
  // contents before state declarations emit. Scalar initializers become explicit
  // power-on attributes after source reset recognition, without minting a reset.
  // Walk instantiated generate scopes too: cgen_memory_* guards its constant
  // init loop with `generate if (INIT_EN)`. All the declarations come first:
  // SystemVerilog initializes every static variable before any `initial` block
  // starts, so a block overrides a declaration wherever the two sit.
  body_drives_.reset();
  body_refs_.reset();
  initial_written_.clear();
  Initial_write_collector initial_writes;
  std::vector<const slang::ast::ValueSymbol*> partial_decl_inits;  // some x/z bits in the initializer
  bool harvest_blocks = false;
  std::function<void(const slang::ast::Scope&)> harvest_initial_values = [&](const slang::ast::Scope& scope) {
    for (const auto& member : scope.members()) {
      if (visit_generate_scope(member, harvest_initial_values)) {
        continue;
      }
      if (const auto [var, init] = declaration_initializer(member); init != nullptr && !harvest_blocks) {
        if (is_entry_array(var->getType())) {
          // Contents of a plain combinational array are never observable, and
          // lower_members reports what is not carried (`var-init-ignored`).
          // The initializer of a table with more entries than this keeps that warning: the table is logic, slow to build.
          static constexpr int64_t kMaxTable = int64_t{1} << 16;
          if (keeps_power_on_contents(*var) && carries_contents(var->getType())
              && (reg_syms_.contains(var) || !var->getType().getCanonicalType().isUnpackedArray() || unpacked_entries(var->getType()) <= kMaxTable)) {
            if (const auto cv = try_eval_const_net(*init)) {
              const auto got = harvest_whole_array(*var, *cv);
              if (got.some) {
                array_decl_inits_.insert(var);
              }
              if (got.some && !got.all) {
                partial_decl_inits.push_back(var);
              }
            }
          }
        } else if (reg_syms_.contains(var) && !is_latch_only(*var)) {
          // `isInteger()` is also true for a 4-state pattern: `logic [7:0] q = 8'hxx`
          // is "no specified power-on value", not a request for a reset to `?`.
          if (auto cv = try_eval_const_net(*init); cv && cv->isInteger() && !cv->integer().hasUnknown()) {
            reg_init_vals_[var] = const_text(cv->integer());
          }
        }
        continue;
      }
      if (member.kind == slang::ast::SymbolKind::ProceduralBlock
          && member.as<slang::ast::ProceduralBlockSymbol>().procedureKind == slang::ast::ProceduralBlockKind::Initial) {
        const auto& pbs = member.as<slang::ast::ProceduralBlockSymbol>();
        if (!harvest_blocks) {
          pbs.getBody().visit(initial_writes);
        } else if (!plusarg_blocks_.contains(&pbs)) {
          initial_harvest_cur_ = &initial_harvest_[&pbs];
          initial_loop_budget_ = kInitial_loop_iterations;
          collect_initial_values(pbs.getBody());
          initial_harvest_cur_ = nullptr;
          if (std::exchange(initial_jump_, Initial_jump::none) != Initial_jump::none) {
            Initial_write_collector writes;  // what the jump skipped is not known
            pbs.getBody().visit(writes);
            forget_inits(writes.written);
          }
          for (const auto* sym : std::exchange(initial_scratch_, {})) {
            eval_ctx_->deleteLocal(sym);
          }
        }
      }
    }
  };
  harvest_initial_values(*body);
  initial_written_ = std::move(initial_writes.written);
  harvest_blocks = true;
  harvest_initial_values(*body);
  // Classify array selectors before declarations. Packed 2-D register handling
  // below uses runtime indexing to choose a Memory. For unpacked arrays, state
  // always remains a Memory; selector constness only controls whether a plain
  // combinational array can be predeclared as its packed accumulator.
  {
    auto is_runtime_sel = [&](const slang::ast::Expression* sel) {
      if (try_eval_int(*sel)) {
        return false;  // folds to a constant (genvar/param/const index)
      }
      // Not directly foldable: still constant after unroll if it references only
      // loop-induction vars / params / genvars. A runtime signal makes it dynamic.
      Static_selector_scan ss;
      ss.loop_vars = &array_indices.loop_vars;
      sel->visit(ss);
      return !ss.all_static;
    };
    for (const auto& [sym, sel] : array_indices.selects) {
      if (is_runtime_sel(sel)) {
        runtime_indexed_arrays.insert(sym);
      }
    }
    // A PACKED 2-D reg `[N][W]` (W>1) is an ARRAY: declare it as `reg x:[N]uW`
    // (one __memory node) rather than flattening it into one N*W-bit flop that
    // every element access then has to bit-slice back out.
    //
    // The selector being constant or not makes NO difference here: both spell
    // the same LGraph memory, and turning a constant-addressed one back into
    // per-element flops is a SYNTHESIS optimization, not a front-end choice.
    // (This gate used to demand `is_runtime_sel(sel)` "for yosys-slang
    // compatibility" — that kept `reg [15:0][56:0] data` as `reg data:u912`
    // with 16 hand-computed `data#[57k..=57k+56]` slices, which is exactly the
    // array-ness the Pyrope emission was losing.)
    // …with ONE exception: an array whose reset (or any other whole-array
    // constant load) is a PER-ELEMENT pattern. That value reaches the declare
    // as one scalar `initial` attr, and a scalar initial on `reg x:[N]uW`
    // BROADCASTS — so `deqPtrVec <= '{…7,6,5,4,3,2,1,0}` came out as every
    // entry resetting to `'b0` and LEC-REFUTED NewRobDeqPtrWrapper. Until the
    // reset can be spelled per entry, those stay a flat bus.
    absl::flat_hash_set<const slang::ast::ValueSymbol*> array_pattern_loaded;
    {
      // ONLY the async-reset arms. Those are the sole place a whole-array
      // CONSTANT load turns into the declare's scalar `initial`, and
      // try_eval_const_net (below) seeds and folds every net driver reachable
      // from the expression — running it over the whole body walks the entire
      // datapath instead. A block with a single edge trigger has no async rung
      // and therefore no reset value to lose.
      std::vector<const slang::ast::Statement*> reset_arms;
      std::function<void(const slang::ast::Scope&)> harvest_reset_arms = [&](const slang::ast::Scope& scope) {
        for (const auto& member : scope.members()) {
          if (visit_generate_scope(member, harvest_reset_arms)) {
            continue;
          }
          if (member.kind != SymbolKind::ProceduralBlock) {
            continue;
          }
          const auto& pbs = member.as<slang::ast::ProceduralBlockSymbol>();
          if (pbs.procedureKind != slang::ast::ProceduralBlockKind::Always && pbs.procedureKind != slang::ast::ProceduralBlockKind::AlwaysFF) {
            continue;
          }
          const auto& stmt = pbs.getBody();
          if (stmt.kind != StatementKind::Timed) {
            continue;
          }
          const auto& timed = stmt.as<slang::ast::TimedStatement>();
          const int nedges = edge_trigger_count(pbs);
          // Peel the same if/else rungs the reset extraction peels: one per
          // extra edge trigger, each rung's THEN arm holding its reset values.
          const slang::ast::Statement* b = &timed.stmt;
          for (int rung = nedges - 1; rung > 0; --rung) {
            while (b->kind == StatementKind::Block) {
              b = &b->as<slang::ast::BlockStatement>().body;
            }
            if (b->kind == StatementKind::List) {
              const slang::ast::Statement* only_cond = nullptr;
              for (const auto* sub : b->as<slang::ast::StatementList>().list) {
                if (sub->kind == StatementKind::Conditional) {
                  only_cond = sub;
                  break;
                }
              }
              if (only_cond == nullptr) {
                break;
              }
              b = only_cond;
            }
            if (b->kind != StatementKind::Conditional) {
              break;
            }
            const auto& cs = b->as<slang::ast::ConditionalStatement>();
            reset_arms.push_back(&cs.ifTrue);
            if (cs.ifFalse == nullptr) {
              break;
            }
            b = cs.ifFalse;
          }
        }
      };
      harvest_reset_arms(*body);

      Whole_store_collector wsc;
      for (const auto* arm : reset_arms) {
        arm->visit(wsc);
      }
      // A memory carries its reset only when the DATAPATH also drives the whole
      // array (`spec_table <= spec_table_next`): that whole-array write is what
      // becomes the memory's `update` bus, and only the update-bus lowering has
      // a reset/init bus to hang the reset on. With per-entry writes alone the
      // reset is silently DROPPED — measured: PMAEntryHandleModule,
      // RegCacheAgeTimer_1 and RobEnqPtrWrapper all LEC-REFUTED that way, and a
      // 4-line `reg m:[4]u8:[initial=0, reset_pin=rst, async=true]` loses its
      // reset today with no diagnostic at all. Such arrays stay a flat flop bus,
      // which does reset correctly, until the memory lowering grows a reset for
      // the per-port shape.
      // EVERY array a reset arm writes — whole or per entry — needs the update
      // bus, not just the ones with a splittable constant pattern: a uniform
      // `if (rst) arr <= '0` loses its reset the same way.
      absl::flat_hash_set<const slang::ast::ValueSymbol*> reset_arrays;
      for (const auto* sym : wsc.touched) {
        int64_t n = 0, lo = 0;
        int w = 0;
        bool sg = false;
        if (is_packed_2d_array(sym->getType(), n, w, sg, lo)) {
          reset_arrays.insert(sym);
        }
      }
      // Those arrays are the ONLY consumer of datapath_whole_written, so with
      // none of them the second whole-body walk has nothing to answer.
      absl::flat_hash_set<const slang::ast::ValueSymbol*> datapath_whole_written;
      if (!reset_arrays.empty()) {
        absl::flat_hash_set<const slang::ast::Expression*> reset_rhs;
        for (const auto& [sym, rhs] : wsc.stores) {
          reset_rhs.insert(rhs);
        }
        Whole_store_collector all;
        body->visit(all);
        for (const auto& [sym, rhs] : all.stores) {
          if (!reset_rhs.contains(rhs)) {
            datapath_whole_written.insert(sym);
          }
        }
      }
      for (const auto* sym : reset_arrays) {
        if (!datapath_whole_written.contains(sym)) {
          array_pattern_loaded.insert(sym);
        }
      }
      for (const auto& [sym, rhs] : wsc.stores) {
        int64_t n = 0, lo = 0;
        int w = 0;
        bool sg = false;
        if (!is_packed_2d_array(sym->getType(), n, w, sg, lo) || n <= 1 || w <= 0) {
          continue;
        }
        if (array_pattern_loaded.contains(sym)) {
          continue;  // staying flat; no lanes needed
        }
        auto cv = try_eval_const_net(*rhs);
        if (!cv || !cv->isInteger()) {
          continue;  // a runtime whole-array load carries no `initial` to broadcast
        }
        auto packed = Dlop::from_pyrope(const_text(cv->integer()));
        if (!packed || packed->is_invalid()) {
          array_pattern_loaded.insert(sym);  // cannot split it -> stay a flat bus
          continue;
        }
        // Lane k is memory ADDRESS k, i.e. declared index `lo + k`
        // (build_unpacked_address addresses an element as `index - lower` in both
        // range directions). Its home in the packed word is `k*w` only when the
        // outer range DESCENDS; an ascending `[0:N-1]` puts index `lo + k` at
        // `(upper - index)*w = (n-1-k)*w`, so the pattern would come out
        // reversed. Every other index computation in this reader branches on
        // isDescending() the same way.
        const auto& outer = sym->getType().getCanonicalType().as<slang::ast::PackedArrayType>();
        const bool descending = outer.range.isDescending();

        std::vector<std::string> lanes;
        lanes.reserve(static_cast<size_t>(n));
        for (int64_t k = 0; k < n; ++k) {
          const int64_t pos = descending ? k : (n - 1 - k);
          const int lsb = static_cast<int>(pos * w);
          lanes.emplace_back(packed->get_mask_op_opt(lsb, lsb + w)->to_pyrope());
        }
        if (std::all_of(lanes.begin(), lanes.end(), [&](const std::string& l) { return l == lanes.front(); })) {
          continue;  // uniform: the scalar `initial` attr broadcasts correctly
        }
        // A pattern. Keep it per entry so the array survives as an array; the
        // async-reset lowering skips its scalar `initial` for these symbols.
        array_reset_lanes_[sym] = std::move(lanes);
      }
    }
    // An array whose sub-word writes cannot ALL be per-chunk write enables would
    // need two read-modify-write splices into one clocked memory word, which
    // `lower_mem_element_splice_write` refuses (the second port's bits are lost
    // to the first on a same-cycle collision). Keep it a flat flop bus, where
    // the same two writes are ordinary composing Set_masks. Minion's
    // `logic [1:0][XregSize-1:0] ex_reg_data` is the shape: one always_ff writes
    // `[0][XregSize-1:CoreGsc32IdxVSize]` and another `[0][CoreGsc32IdxVSize-1:0]`,
    // two different widths under two different enables.
    absl::flat_hash_map<const slang::ast::ValueSymbol*, Sub_word_write_collector::Shape> sub_word_widths;
    {
      Sub_word_write_collector swc;
      swc.widths = &sub_word_widths;
      swc.eval = [this](const slang::ast::Expression& e) { return try_eval_int(e); };
      body->visit(swc);
    }

    // One decision per SYMBOL: the selector no longer participates (a constant
    // and a runtime index spell the same LGraph memory), so a 16-entry bank
    // must not re-run the whole gate once per element access.
    absl::flat_hash_set<const slang::ast::ValueSymbol*> packed_sel_seen;
    for (const auto& entry : array_indices.packed_selects) {
      const auto* sym = entry.first;
      if (!packed_sel_seen.insert(sym).second) {
        continue;
      }
      int64_t n = 0, lo = 0;
      int w = 0;
      bool sg = false;
      // An OUTPUT reg must stay a flat flop bus — its q pin IS the port driver;
      // memory-izing it would leave the output undriven (dcache's
      // `output [Sets][Ways] hlock_state_o` read at runtime indices). So must
      // an array written through a whole-array range select: a Memory has one
      // write port per element store and no place to put `arr[2:1] <= v`, so
      // the write is silently dropped (the memory instantiates with
      // `wr_enable_0(1'b0)`).
      if (auto it = sub_word_widths.find(sym);
          it != sub_word_widths.end() && (written_on_several_clocks(*sym) ? it->second.whole_updates() : it->second.unrepresentable_as_memory())) {
        continue;  // mixed sub-word write shapes: see Sub_word_write_collector
      }
      // So must an ASCENDING `[0:N-1]` array: Verilog packs its element 0 in
      // the MOST significant bits, while a memory's packed view (the whole
      // value read and written) puts entry 0 at bit 0, so memory-izing it
      // mirrored every element access against the whole value.
      if (reg_syms_.contains(sym) && !output_syms_.contains(sym) && !array_range_written.contains(sym) && !array_pattern_loaded.contains(sym)
          && !bit_regs_.contains(sym) && !is_tracked(*sym) && is_packed_2d_array(sym->getType(), n, w, sg, lo)
          && sym->getType().getCanonicalType().as<slang::ast::PackedArrayType>().range.isDescending()) {
        packed_mem_regs_.insert(sym);
      }
    }
  }
  // Decided BEFORE the declares run, because it renames the registers and takes
  // the variables off the memory path.
  split_mixed_state();
  settle_packed_array_contents();
  for (const auto* var : partial_decl_inits) {
    if (array_decl_inits_.contains(var) && !keeps_unknown_bits(*var)) {
      emit_warning(slang::SourceRange(var->location, var->location), "var-init-ignored", "unsupported",
                   absl::StrCat("the x/z bits in the initializer of '", var->name, "' are not kept: they power on as 0"));
    }
  }
  prepare_drive_state();
  // Hoist every state reg's declare to module start: drivers emit in
  // dataflow order, so a comb reader sorted before the owning edge process
  // must already see the declare (reg q-reads are order-free only once
  // declared). Output regs declare here too - the q pin IS the output.
  // reg_syms_ is a pointer-keyed flat_hash_set whose iteration order abseil
  // perturbs by the table's heap address (so it varies run-to-run under ASLR).
  // Emitting the declares — and the order-sensitive lname_of `_sN` name
  // uniquing — in that order makes the IR (and occasionally the generated
  // signal names) nondeterministic. Emit in a stable source-location order.
  {
    for (const auto* sym : emit_ordered(reg_syms_)) {
      declare_reg(sym->as<slang::ast::ValueSymbol>());
    }
  }

  // Pre-declare COMBINATIONAL flattenable arrays as flat packed buses
  // (declare_unpacked's flatten branch): they must be declared before any
  // element access lowers, so resolve_packed_lvalue and the read path see them
  // as flat (bit-slice) symbols rather than memories. Flatten an array of a
  // packed AGGREGATE (struct/union — its `.field` writes need composition) or a
  // plain-vector array that is never runtime-indexed (its bit-slice writes need
  // composition too, and constant offsets make flattening exact).
  // A MULTI-dimensional array is also pre-declared from INSIDE a generate block
  // (`top` false below), because its seed has to dominate every element store
  // wherever the array lives; the flatten-branch rules stay module-scope only,
  // where they were tuned.
  std::function<void(const slang::ast::Scope&, bool)> predeclare_arrays = [&](const slang::ast::Scope& scope, bool top) {
    for (const auto& member : scope.members()) {
      if (visit_generate_scope(member, [&](const slang::ast::Scope& s) { predeclare_arrays(s, /*top=*/false); })) {
        continue;
      }
      if (member.kind != slang::ast::SymbolKind::Variable) {
        continue;
      }
      const auto& vsym = member.as<slang::ast::VariableSymbol>();
      if (reg_syms_.contains(&vsym) || declared_.contains(&vsym)) {
        continue;
      }
      const auto& ct = vsym.getType().getCanonicalType();
      // A module-scope STRUCT variable is pre-declared too — but INSIDE
      // lower_members, right after the wire classification (see the
      // "struct pre-declare" block there). Pre-declaring it here locked every
      // struct net into `mut`, because declare_struct_leaves consults
      // `wire_syms_`, which lower_members only fills later: a reader sorted
      // ahead of its writer then resolved to nil and the connection was SEVERED
      // (minion's id_vpu_core_ctrl, f8_trans_rom_response). It still lands at
      // module top, so the reason this pre-declare exists at all — a lazy
      // declare would emit the leaf declares INSIDE the first use's if/uif arm,
      // and a dotted poison store in a unique_if arm survives the branch merge
      // in a field-store form tolg cannot lower (trans_top's f5_rom_response_l)
      // — is unchanged.
      if (ct.kind != slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
        continue;
      }
      // Walk the whole unpacked dim chain: a MULTI-dimensional array's element
      // type is another unpacked array, and stopping at the first level skipped
      // every 2-D array here.
      const slang::ast::Type* leaf = &ct.as<slang::ast::FixedSizeUnpackedArrayType>().elementType.getCanonicalType();
      bool multidim = false;
      while (leaf->kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
        multidim = true;
        leaf = &leaf->as<slang::ast::FixedSizeUnpackedArrayType>().elementType.getCanonicalType();
      }
      const auto& elem = *leaf;
      if (!elem.isIntegral()) {
        continue;
      }
      const bool aggregate = elem.isStruct() || elem.isPackedUnion();
      const bool const_indexed = !runtime_indexed_arrays.contains(&vsym);
      // A MULTI-dimensional array is pre-declared whatever its selectors are: it
      // never takes the flatten branch, so declare_unpacked gives it a linearized
      // array plus the whole-array poison seed its first element store splices
      // onto — and a LAZY declare would drop that seed inside the first use's
      // if/case arm, leaving the array unseeded on every other path.
      if (multidim || (top && (aggregate || const_indexed))) {
        if (keeps_array_form(vsym)) {
          (void)lname_of(vsym);  // named here, declared once the order of its drivers is known
          undecided_arrays_.push_back(&vsym);
          continue;
        }
        declare_value_symbol(vsym, /*force_reg=*/false);
      }
    }
  };
  predeclare_arrays(*body, /*top=*/true);
  declare_xmr_nets(*body);

  // The X-default poison-init for combinational outputs is emitted inside
  // lower_members (after wire classification: a wire-classified output must
  // NOT get the poison store — the wire is single-driver, and a split wire's
  // accumulator carries the poison as its declare init instead).

  // History flops belong to this body only: a parent's chains must not be
  // updated inside a child lowered after (or during) it.
  auto outer_past = std::exchange(past_chain_, {});
  declare_past_chains(*body);
  lower_members(*body);
  bind_interface_outputs();
  bind_xmr_exports(*body);
  emit_past_chain_updates();
  past_chain_ = std::move(outer_past);
  finalize_pending_async_resets();
  clock_unwritten_bits();
  for (const auto* sym : emit_ordered(reg_init_applied_)) {
    if (split_state_.contains(sym)) {
      emit_split_inits(*sym);
      continue;
    }
    if (reset_attr_syms_.contains(sym)) {
      continue;
    }
    emit_reg_reset_attrs(*sym, reg_init_vals_.at(sym), "false", true, false, false);
  }

  bool ok = !module_failed_;
  if (ok) {
    lowered_[body] = builder_.lnast;
    ordered_lnasts_.push_back(builder_.lnast);
  }

  return ok;
}

// comp_type_array declare for an unpacked array (a verilog memory). The
// fwd=0 attr rides ahead of the declare: verilog nonblocking memory writes
// never forward to same-cycle reads (Pyrope reg arrays default to
// program-order forwarding).
// Walk an `initial` block body, recording constant scalar-register and
// `mem[const]` assignments. Direct assignments and constant-bounded for loops
// are captured, and so is the value of a plain variable that only `initial`
// blocks use (is_initial_scratch), for the statements after it. Anything else
// is skipped: the first thing skipped is noted (note_initial_dropped) for the
// block's `initial-ignored` warning, and what it writes has no known power-on
// value any more. Keeping the value from before it would state contents the
// source replaces.
void Slang_context::collect_initial_values(const slang::ast::Statement& stmt) {
  using slang::ast::ExpressionKind;
  using slang::ast::StatementKind;
  const auto drop = [&](slang::SourceRange where, std::string what) {
    note_initial_dropped(where, std::move(what));
    Initial_write_collector writes;
    stmt.visit(writes);
    forget_inits(writes.written);
  };
  // An operand that itself writes scratch (`m[n++] = 1`) can be evaluated more than once here.
  const auto writes_scratch = [&](std::initializer_list<const slang::ast::Expression*> operands) {
    if (initial_scratch_.empty()) {
      return false;
    }
    Initial_write_collector writes;
    for (const auto* operand : operands) {
      operand->visit(writes);
    }
    return std::ranges::any_of(writes.written, [&](const auto* sym) { return initial_scratch_.contains(sym); });
  };
  switch (stmt.kind) {
    case StatementKind::Empty              : return;
    case StatementKind::VariableDeclaration: {
      // `automatic int x = 4 * i;` sets x each time control gets here. (A for
      // header declares its counter so too: the loop binds it again.)
      const auto& var = stmt.as<slang::ast::VariableDeclStatement>().symbol;
      if (var.lifetime == slang::ast::VariableLifetime::Automatic && is_initial_scratch(var)) {
        const auto* init = var.getInitializer();
        const auto value = init == nullptr ? std::optional<slang::ConstantValue>(slang::ConstantValue()) : try_eval(*init);
        if (value) {
          initial_scratch_.insert(&var);
          eval_ctx_->createLocal(&var, *value);
        } else {
          forget_inits({&var});
        }
      }
      return;
    }
    case StatementKind::Conditional: {
      const auto& branch = stmt.as<slang::ast::ConditionalStatement>();
      if (std::ranges::any_of(branch.conditions, [&](const auto& c) { return writes_scratch({c.expr}); })) {
        drop(stmt.sourceRange, "a conditional initializer whose guard writes a variable");
      } else if (const auto taken = const_cond_value(branch)) {
        if (*taken) {
          collect_initial_values(branch.ifTrue);
        } else if (branch.ifFalse) {
          collect_initial_values(*branch.ifFalse);
        }
      } else {
        drop(stmt.sourceRange, "a conditional initializer with a nonconstant guard");
      }
      return;
    }
    case StatementKind::List:
      for (const auto* s : stmt.as<slang::ast::StatementList>().list) {
        collect_initial_values(*s);
      }
      return;
    case StatementKind::Block              : collect_initial_values(stmt.as<slang::ast::BlockStatement>().body); return;
    case StatementKind::ExpressionStatement: {
      const auto& e = stmt.as<slang::ast::ExpressionStatement>().expr;
      if (e.kind == ExpressionKind::Call) {
        const auto& call = e.as<slang::ast::CallExpression>();
        const auto name = call.isSystemCall() ? call.getSubroutineName() : std::string_view{};
        if (name == "$readmemh" || name == "$readmemb") {
          auto args = call.arguments();
          auto bad = [&] {
            emit_unsupported(e.sourceRange, "readmem-unsupported",
                             "$readmemh/$readmemb requires a constant filename and a whole zero-based, one-dimensional integral "
                             "memory; bounds and mixed initializers are unsupported");
          };
          if (args.size() != 2) {
            bad();
            return;
          }
          // Slang binds an output argument as a synthetic assignment to an
          // EmptyArgument RHS. The memory itself is its lvalue, not the wrapper.
          const auto* memory = args[1];
          if (memory->kind == ExpressionKind::Assignment) {
            memory = &memory->as<slang::ast::AssignmentExpression>().left();
          }
          if (memory->kind != ExpressionKind::NamedValue) {
            bad();
            return;
          }
          const auto& sym = memory->as<slang::ast::NamedValueExpression>().symbol;
          const auto& type = sym.getType().getCanonicalType();
          auto filename = try_eval(*args[0]);
          if (!filename || (!filename->isString() && !filename->isInteger()) || type.kind != SymbolKind::FixedSizeUnpackedArrayType) {
            bad();
            return;
          }
          if (filename->isInteger() && filename->integer().hasUnknown()) {
            bad();
            return;
          }
          auto text = filename->convertToStr();
          const auto& array = type.as<slang::ast::FixedSizeUnpackedArrayType>();
          if (!text.isString() || text.str().empty() || text.str().find('\0') != std::string::npos || array.range.lower() != 0
              || !array.elementType.isIntegral() || array.elementType.isStruct() || array.elementType.isPackedUnion() || sym.getInitializer() != nullptr
              || mem_init_images_.contains(&sym) || mem_init_vals_.contains(&sym)) {
            bad();
            return;
          }
          // SV filenames retain runtime-cwd semantics, unlike source-relative Pyrope calls.
          mem_init_images_[&sym] = hlop::memory_image_command(name == "$readmemh" ? 16 : 2, text.str());
          reg_syms_.insert(&sym);
          readmem_calls_.insert(&e);
        } else {
          drop(e.sourceRange, absl::StrCat("a call to ", call.isSystemCall() ? name : call.getSubroutineName()));
        }
        return;
      }
      // The body of a loop writes the counter of a loop around it, or a
      // statement updates scratch (`n += 2`, `n[3:0] = 5`).
      const slang::ast::Expression* target = nullptr;
      const auto* assign = e.as_if<slang::ast::AssignmentExpression>();
      if (assign != nullptr) {
        target = &assign->left();
      } else if (const auto* unary = e.as_if<slang::ast::UnaryExpression>(); unary != nullptr && slang::ast::OpInfo::isLValue(unary->op)) {
        target = &unary->operand();
      }
      // A nonblocking write takes effect after the statements that follow it.
      if (assign != nullptr && assign->isNonBlocking()) {
        Initial_write_collector writes;
        writes.target(*target);
        if (std::ranges::any_of(writes.written, [&](const auto* sym) { return is_initial_scratch(*sym); })) {
          drop(e.sourceRange, "a nonblocking write to a variable that is not a register");
          return;
        }
      }
      if (const auto* written = target != nullptr && eval_ctx_ ? lhs_base_symbol(*target) : nullptr;
          written != nullptr && eval_ctx_->findLocal(written) != nullptr) {
        if (initial_scratch_.contains(written)) {
          if (!try_eval(e)) {
            drop(e.sourceRange, absl::StrCat("a value for '", written->name, "' that is not a known constant"));
          }
          return;
        }
        if (target->kind == ExpressionKind::NamedValue) {
          if (!try_eval(e)) {
            drop(e.sourceRange, "a write to a loop counter that is not a constant");
            initial_jump_ = Initial_jump::block;  // what the loops store after it is not known
          }
          return;
        }
      }
      // `x += 1` reads the power-on value it would define: not an initializer.
      if (e.kind != ExpressionKind::Assignment || e.as<slang::ast::AssignmentExpression>().isCompound()) {
        drop(e.sourceRange, "an expression that is not a plain assignment");
        return;
      }
      const auto& as = e.as<slang::ast::AssignmentExpression>();
      const auto& lhs = as.left();
      if (writes_scratch({&lhs, &as.right()})) {
        drop(e.sourceRange, "an assignment whose operands write a variable");
        return;
      }
      std::optional<slang::ConstantValue> value;
      if (lhs.kind == ExpressionKind::NamedValue && !is_entry_array(*lhs.type)) {
        value = try_eval_const_net(as.right());
      } else if (carries_contents(*lhs.type)) {
        value = try_eval(as.right());
        const auto* rhs = &as.right();
        while (rhs->kind == ExpressionKind::Conversion) {
          rhs = &rhs->as<slang::ast::ConversionExpression>().operand();
        }
        if (!value && eval_ctx_ && rhs->kind == ExpressionKind::Call) {
          const Written_locals locals;
          Initializer_reads reads(locals, initializer_functions_, &*eval_ctx_);
          rhs->visit(reads);
          if (reads.valid) {
            const auto saved_flags = eval_ctx_->flags;
            eval_ctx_->flags |= slang::ast::EvalFlags::RequireConstant;
            value = try_eval(as.right());
            eval_ctx_->flags = saved_flags;
          }
        }
      }
      harvest_initial_store(lhs, value, e.sourceRange);
      return;
    }
    case StatementKind::ForLoop: {
      if (!eval_ctx_) {
        drop(stmt.sourceRange, "a for loop");
        return;
      }
      const auto& loop = stmt.as<slang::ast::ForLoopStatement>();
      std::vector<const slang::ast::ValueSymbol*> locals;
      bool valid = true;
      for (const auto* lv : loop.loopVars) {
        slang::ConstantValue init;
        if (const auto* ie = lv->getInitializer()) {
          if (auto cv = try_eval(*ie)) {
            init = *cv;
          }
        }
        if (init.bad()) {
          valid = false;
          break;
        }
        eval_ctx_->createLocal(lv, init);
        initial_scratch_.erase(lv);  // a counter now
        locals.push_back(lv);
      }
      if (valid && loop.loopVars.empty()) {
        for (const auto* ie : loop.initializers) {
          if (ie->kind != ExpressionKind::Assignment) {
            valid = false;
            break;
          }
          const auto& assign = ie->as<slang::ast::AssignmentExpression>();
          if (assign.left().kind != ExpressionKind::NamedValue) {
            valid = false;
            break;
          }
          const auto& sym = assign.left().as<slang::ast::NamedValueExpression>().symbol;
          auto cv = try_eval(assign.right());
          if (!cv) {
            valid = false;
            break;
          }
          eval_ctx_->createLocal(&sym, *cv);
          initial_scratch_.erase(&sym);
          locals.push_back(&sym);
        }
      }

      // Only values come out of this loop, no logic, so a memory with more
      // entries than unroll_limit is walked too.
      int64_t iterations = 0;
      bool too_long = false;
      while (valid) {
        if (loop.stopExpr != nullptr) {
          auto stop = try_eval(*loop.stopExpr);
          if (!stop) {
            valid = false;
            break;
          }
          if (!stop->isTrue()) {
            break;
          }
        }
        --initial_loop_budget_;
        if (iterations++ >= options_.unroll_limit && initial_loop_budget_ < 0) {
          valid = false;
          too_long = true;
          break;
        }
        collect_initial_values(loop.body);
        if (initial_jump_ != Initial_jump::none) {  // what the jump skips is not known
          valid = false;
          break;
        }
        if (loop.stopExpr == nullptr && loop.steps.empty()) {
          valid = false;
          break;
        }
        for (const auto* step : loop.steps) {
          if (!try_eval(*step)) {
            valid = false;
            break;
          }
        }
      }
      for (const auto* lv : locals) {
        eval_ctx_->deleteLocal(lv);
      }
      if (!valid) {
        // Never retain a partial loop initialization -- for the SCALAR register
        // values too, or an over-unroll_limit loop leaves a register holding the
        // last walked iteration's value as its power-on/reset state.
        drop(stmt.sourceRange, too_long ? absl::StrCat("a for loop past the ", kInitial_loop_iterations, " iterations that a block can have")
                                        : "a for loop whose bounds or steps do not fold to constants");
      }
      if (initial_jump_ == Initial_jump::loop) {
        initial_jump_ = Initial_jump::none;
      }
      return;
    }
    case StatementKind::Break:
    case StatementKind::Continue:
      note_initial_dropped(stmt.sourceRange, absl::StrCat("a ", slang::ast::toString(stmt.kind), " statement"));
      initial_jump_ = std::max(initial_jump_, Initial_jump::loop);
      return;
    case StatementKind::Return:
    case StatementKind::Disable:
      note_initial_dropped(stmt.sourceRange, absl::StrCat("a ", slang::ast::toString(stmt.kind), " statement"));
      initial_jump_ = Initial_jump::block;
      return;
    default: drop(stmt.sourceRange, absl::StrCat("a ", slang::ast::toString(stmt.kind), " statement")); return;
  }
}

// One assignment of an `initial` block; `value` is empty when it is not a
// constant. What no register or array takes is noted for the block's warning,
// and its target has no known power-on value any more.
void Slang_context::harvest_initial_store(const slang::ast::Expression& lhs, const std::optional<slang::ConstantValue>& value, slang::SourceRange where) {
  using slang::ast::ExpressionKind;
  const auto named = [](const slang::ast::Symbol* sym) { return sym == nullptr ? std::string("a concatenation") : absl::StrCat("'", sym->name, "'"); };
  const auto drop = [&](std::string what) {
    note_initial_dropped(where, std::move(what));
    Initial_write_collector writes;
    writes.target(lhs);
    forget_inits(writes.written);
  };
  if (lhs.kind == ExpressionKind::Concatenation && value && value->isInteger()) {
    // `{x, y} = 8'h53`: each operand takes its slice, the last one the low bits.
    const auto ops = lhs.as<slang::ast::ConcatenationExpression>().operands();
    int32_t lsb = 0;
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
      const auto width = static_cast<int32_t>((*it)->type->getBitWidth());
      if (width == 0) {
        drop(absl::StrCat("a write to part of ", named(nullptr)));
        return;
      }
      auto part = value->integer().slice(lsb + width - 1, lsb);
      part.setSigned((*it)->type->isSigned());
      harvest_initial_store(**it, slang::ConstantValue(std::move(part)), where);
      lsb += width;
    }
    return;
  }
  if (lhs.kind == ExpressionKind::NamedValue) {
    const auto* sym = &lhs.as<slang::ast::NamedValueExpression>().symbol;
    if (is_entry_array(sym->getType()) && keeps_power_on_contents(*sym)) {
      if (mem_init_images_.contains(sym)) {
        emit_unsupported(where, "readmem-mixed-init", "file preload cannot be mixed with an initial assignment of the memory");
        return;
      }
      if (initial_harvest_cur_ != nullptr) {
        initial_harvest_cur_->element_targets.push_back(sym);
      }
      const auto got = value ? harvest_whole_array(*sym, *value) : Harvested{.shaped = false};
      if (!got.shaped) {
        drop(absl::StrCat("a value for ", named(sym), " that is not a known constant"));
      } else if (!got.all && !keeps_unknown_bits(*sym)) {
        note_initial_dropped(where, absl::StrCat("the x/z bits of a value for ", named(sym)));
      }
    } else if (reg_syms_.contains(sym) && !is_latch_only(*sym) && !is_entry_array(sym->getType())) {
      // An x/z pattern is "no specified power-on value" (see the declaration
      // harvest): do not turn `initial q = 'x` into a reset to `?`.
      if (value && value->isInteger() && !value->integer().hasUnknown()) {
        reg_init_vals_[sym] = const_text(value->integer());
      } else {
        drop(absl::StrCat("a value for ", named(sym), " that is not a known constant"));
      }
    } else if (is_initial_scratch(*sym)) {
      if (value && value->isInteger() && (sym->getType().isFourState() || !value->integer().hasUnknown())) {
        initial_scratch_.insert(sym);
        eval_ctx_->createLocal(sym, *value);
      } else {
        drop(absl::StrCat("a value for ", named(sym), " that is not a known constant"));
      }
    } else {
      drop(absl::StrCat("a whole write to ", named(sym), ", which is not a plain register"));
    }
    return;
  }
  // `m[i]`, or `m[i][j]` of a multi-dimensional unpacked array: the selectors, outermost dimension first.
  std::vector<const slang::ast::Expression*> sels;
  const auto* root = &lhs;
  while (root->kind == ExpressionKind::ElementSelect) {
    sels.push_back(&root->as<slang::ast::ElementSelectExpression>().selector());
    root = &root->as<slang::ast::ElementSelectExpression>().value();
  }
  std::reverse(sels.begin(), sels.end());
  const auto* sym = !sels.empty() && root->kind == ExpressionKind::NamedValue ? &root->as<slang::ast::NamedValueExpression>().symbol : nullptr;
  // Keyed by the memory ENTRY, the way every access site addresses it
  // (build_unpacked_address: `index - lower`, row-major), so `mem [1:4]` fills
  // entry 0 from `mem[1]`.
  const slang::ast::Type* target = sym == nullptr ? nullptr : &sym->getType();
  bool selects_entry = sym != nullptr;
  bool known_index = true;
  bool in_range = true;
  int64_t entry = 0;
  for (size_t i = 0; i < sels.size() && selects_entry; ++i) {
    const auto& ct = target->getCanonicalType();
    const auto idx = try_eval_int(*sels[i]);
    known_index = known_index && idx.has_value();
    int64_t n = 0;
    int64_t lower = 0;
    int w = 0;
    bool sg = false;
    if (ct.kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
      const auto& arr = ct.as<slang::ast::FixedSizeUnpackedArrayType>();
      n = static_cast<int64_t>(arr.range.width());
      lower = arr.range.lower();
      target = &arr.elementType;
      entry *= n;
    } else if (i > 0) {
      selects_entry = false;  // bits of one entry
      break;
    } else if (is_packed_2d_array(ct, n, w, sg, lower)) {
      target = &ct.as<slang::ast::PackedArrayType>().elementType;
    } else {
      selects_entry = false;  // a bit of a vector
      break;
    }
    const int64_t offset = idx.value_or(0) - lower;
    in_range = in_range && (n == 0 || (offset >= 0 && offset < n));
    entry += offset;
  }
  if (!selects_entry) {
    drop(absl::StrCat("a write to part of ", named(lhs_base_symbol(lhs))));
    return;
  }
  if (mem_init_images_.contains(sym)) {
    emit_unsupported(where, "readmem-mixed-init", "file preload cannot be mixed with indexed initial assignments");
    return;
  }
  entry *= unpacked_entries(*target);  // `m[i] = '{...}` of a multi-dimensional array fills a row
  // The value keeps its SVInt (it is already converted to the element type): an
  // int64 loses the sign of a wide unsigned value and cannot hold one of 2^64
  // or more. A write outside the declared range does nothing.
  Harvested got;
  if (known_index && value && in_range) {
    harvest_array_contents(*sym, *target, *value, entry, got);
  }
  if (!known_index || !value || !got.shaped) {
    drop(absl::StrCat("an element write to ", named(sym), " whose index or value is not a known constant"));
    return;
  }
  if (in_range && !got.all && !keeps_unknown_bits(*sym)) {
    note_initial_dropped(where, absl::StrCat("the x/z bits of an element write to ", named(sym)));
  }
  if (initial_harvest_cur_ != nullptr) {
    initial_harvest_cur_->element_targets.push_back(sym);
  }
}

void Slang_context::set_entry_init(const slang::ast::ValueSymbol& sym, int64_t entry, const slang::SVInt& value) {
  if (!array_init_unknown_.contains(&sym)) {
    mem_init_vals_[&sym].insert_or_assign(entry, value);
  }
}

// These variables get values the reader does not know: they have no power-on
// value, rather than the one an earlier initializer gave them.
void Slang_context::forget_inits(const absl::flat_hash_set<const slang::ast::ValueSymbol*>& syms) {
  for (const auto* sym : syms) {
    if (eval_ctx_) {
      eval_ctx_->deleteLocal(sym);  // scratch, or the counter of a loop: that loop then drops
    }
    reg_init_vals_.erase(sym);
    if (is_entry_array(sym->getType())) {
      mem_init_vals_.erase(sym);
      array_init_unknown_.insert(sym);
    }
  }
}

// A plain variable of this module that nothing but its `initial` blocks names:
// it only carries a value from one of their statements to the next, so the
// hardware never shows it.
bool Slang_context::is_initial_scratch(const slang::ast::ValueSymbol& sym) {
  if (initial_scratch_.contains(&sym)) {
    return true;
  }
  if (!eval_ctx_ || body_ == nullptr || sym.kind != SymbolKind::Variable || !sym.getType().isIntegral() || is_entry_array(sym.getType())
      || reg_syms_.contains(&sym) || input_syms_.contains(&sym) || output_syms_.contains(&sym) || plusarg_vars_.contains(&sym)) {
    return false;
  }
  const auto* scope = sym.getParentScope();
  while (scope != nullptr && scope != body_) {
    scope = scope->asSymbol().getParentScope();
  }
  if (scope == nullptr) {
    return false;  // a package's
  }
  if (!body_refs_) {
    struct Refs : public slang::ast::ASTVisitor<Refs, slang::ast::VisitFlags::AllGood> {
      absl::flat_hash_set<const slang::ast::ValueSymbol*> named;
      void handle(const slang::ast::ValueExpressionBase& e) { named.insert(&e.symbol); }
      void handle(const slang::ast::InstanceSymbol& inst) { inst.visitExprs(*this); }
      void handle(const slang::ast::ProceduralBlockSymbol& block) {
        if (block.procedureKind != slang::ast::ProceduralBlockKind::Initial) {
          visitDefault(block);
        }
      }
    } refs;
    body_->visit(refs);
    body_refs_ = std::move(refs.named);
  }
  if (body_refs_->contains(&sym)) {
    return false;
  }
  const auto exports = xmr_exports_.find(body_);  // what other modules read of this one
  return exports == xmr_exports_.end() || std::ranges::none_of(exports->second, [&](const auto& path) { return path.find(sym.name) != std::string::npos; });
}

// Contents that ride a memory's `initial=` keep an x bit as `?`.
bool Slang_context::keeps_unknown_bits(const slang::ast::ValueSymbol& sym) const {
  return reg_syms_.contains(&sym) && !flat_port_syms_.contains(&sym) && !flat_array_syms_.contains(&sym)
         && (sym.getType().getCanonicalType().isUnpackedArray() || packed_mem_regs_.contains(&sym));
}

// An array whose power-on contents are kept per entry (mem_init_vals_): any
// unpacked array, or a packed one whose elements are wider than one bit.
bool Slang_context::is_entry_array(const slang::ast::Type& type) {
  int64_t n = 0;
  int64_t lower = 0;
  int w = 0;
  bool sg = false;
  return type.getCanonicalType().isUnpackedArray() || is_packed_2d_array(type, n, w, sg, lower);
}

// Does the hardware ever show the initial contents of this array? State does,
// and so does an entry nothing drives, up to a whole constant table. A
// combinational driver replaces the entries it writes at time zero. An undriven
// PACKED array with a declaration initializer is an ordinary constant
// (undriven_init_).
bool Slang_context::keeps_power_on_contents(const slang::ast::ValueSymbol& sym) {
  if (is_latch_only(sym) || plusarg_vars_.contains(&sym)) {
    return false;
  }
  if (reg_syms_.contains(&sym)) {
    return true;
  }
  if (input_syms_.contains(&sym) || output_syms_.contains(&sym)) {
    return false;
  }
  const auto* writes = module_writes(sym);
  if (writes == nullptr) {
    return true;
  }
  // Drivers that name the entries they write can leave some of them alone.
  const auto& ct = sym.getType().getCanonicalType();
  return !writes->every && ct.hasFixedRange() && static_cast<int64_t>(writes->entries.size()) < static_cast<int64_t>(ct.getFixedRange().width());
}

// Record the constant `cv` of type `type` as the contents of `sym` from entry
// `first` on. Entry k of a dimension is its element of index `lower + k` and
// the dimensions linearize row-major, as every access site addresses them; the
// first element of an unpacked array value is the one of the LEFT index. An
// entry with no known bit specifies nothing, whatever it held before.
void Slang_context::harvest_array_contents(const slang::ast::ValueSymbol& sym, const slang::ast::Type& type, const slang::ConstantValue& cv, int64_t first,
                                           Harvested& got) {
  const auto& ct = type.getCanonicalType();
  if (ct.kind != slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
    if (!cv.isInteger()) {
      got.shaped = false;
      return;
    }
    const auto& value = cv.integer();
    got.all = got.all && !value.hasUnknown();
    got.some = got.some || !value.hasUnknown() || value.countXs() + value.countZs() < value.getBitWidth();
    set_entry_init(sym, first, value);
    return;
  }
  const auto& arr = ct.as<slang::ast::FixedSizeUnpackedArrayType>();
  const auto width = static_cast<int64_t>(arr.range.width());
  if (!cv.isUnpacked() || static_cast<int64_t>(cv.elements().size()) != width) {
    got.shaped = false;
    return;
  }
  const int64_t stride = unpacked_entries(arr.elementType);
  for (int64_t k = 0; k < width && got.shaped; ++k) {
    const int64_t entry = arr.range.isDescending() ? width - 1 - k : k;
    harvest_array_contents(sym, arr.elementType, cv.elements()[static_cast<size_t>(k)], first + entry * stride, got);
  }
}

// The contents become one packed literal, and a Dlop holds less than 2^21 bits
// (its size is a 16-bit count of 64-bit words): a simulation-sized array keeps
// its warning instead.
bool Slang_context::carries_contents(const slang::ast::Type& type) {
  static constexpr uint64_t max_bits = uint64_t{1} << 20;
  return type.getBitstreamWidth() <= max_bits;
}

// harvest_array_contents for a constant the source gives to the whole array: it
// replaces everything the array held. A constant with no known bit leaves no
// contents, the same as no initializer.
Slang_context::Harvested Slang_context::harvest_whole_array(const slang::ast::ValueSymbol& sym, const slang::ConstantValue& cv) {
  const auto& type = sym.getType();
  int64_t n = 0;
  int64_t lower = 0;
  int w = 0;
  bool sg = false;
  Harvested got;
  mem_init_vals_.erase(&sym);
  array_init_unknown_.erase(&sym);
  if (!is_packed_2d_array(type, n, w, sg, lower)) {
    harvest_array_contents(sym, type, cv, 0, got);
  } else if (!cv.isInteger()) {
    got.shaped = false;
  } else {
    const auto packed = cv.integer().resize(static_cast<slang::bitwidth_t>(n * w));
    const auto& elem = type.getCanonicalType().as<slang::ast::PackedArrayType>().elementType;
    const bool descending = type.getCanonicalType().as<slang::ast::PackedArrayType>().range.isDescending();
    for (int64_t k = 0; k < n; ++k) {
      const auto lsb = static_cast<int32_t>((descending ? k : n - 1 - k) * w);
      auto entry = packed.slice(lsb + w - 1, lsb);
      entry.setSigned(sg);
      harvest_array_contents(sym, elem, slang::ConstantValue(std::move(entry)), k, got);
    }
  }
  if (!got.shaped || !got.some) {
    mem_init_vals_.erase(&sym);
  }
  return got;
}

// The edge events of a clocked process, sorted: the same list means the same
// clock and asynchronous resets. An event that is not a plain signal is taken
// to be unlike any other.
std::vector<std::string> Slang_context::event_list(const slang::ast::ProceduralBlockSymbol& pbs) {
  std::vector<std::string> all;
  std::function<void(const slang::ast::TimingControl&)> walk = [&](const slang::ast::TimingControl& tc) {
    if (tc.kind == slang::ast::TimingControlKind::EventList) {
      for (const auto* event : tc.as<slang::ast::EventListControl>().events) {
        walk(*event);
      }
      return;
    }
    if (tc.kind != slang::ast::TimingControlKind::SignalEvent) {
      return;
    }
    const auto& event = tc.as<slang::ast::SignalEventControl>();
    std::string path;
    const auto* e = &event.expr;
    while (e->kind == ExpressionKind::Conversion || e->kind == ExpressionKind::MemberAccess || e->kind == ExpressionKind::ElementSelect) {
      if (e->kind == ExpressionKind::Conversion) {
        e = &e->as<slang::ast::ConversionExpression>().operand();
      } else if (e->kind == ExpressionKind::MemberAccess) {
        absl::StrAppend(&path, ".", e->as<slang::ast::MemberAccessExpression>().member.name);
        e = &e->as<slang::ast::MemberAccessExpression>().value();
      } else {
        const auto& select = e->as<slang::ast::ElementSelectExpression>();
        const auto index = try_eval_int(select.selector());
        if (!index) {
          break;
        }
        absl::StrAppend(&path, "[", *index, "]");
        e = &select.value();
      }
    }
    const auto* sym = lhs_base_symbol(*e);
    const bool plain = sym != nullptr && (e->kind == ExpressionKind::NamedValue || e->kind == ExpressionKind::HierarchicalValue);
    all.push_back(
        absl::StrCat(static_cast<int>(event.edge), " ", absl::Hex(plain ? reinterpret_cast<uintptr_t>(sym) : reinterpret_cast<uintptr_t>(&pbs)), path));
  };
  if (const auto& body = pbs.getBody(); edge_trigger_count(pbs) > 0) {
    walk(body.as<slang::ast::TimedStatement>().timing);
  } else {
    all.push_back(absl::StrCat("latch ", absl::Hex(reinterpret_cast<uintptr_t>(&pbs))));
  }
  std::sort(all.begin(), all.end());
  return all;
}

// Do several events write this memory? A partial write then enables just its
// bits: the entry it would read back and store whole may be changing.
bool Slang_context::written_on_several_clocks(const slang::ast::Symbol& sym) {
  const auto [it, fresh] = several_clocks_.try_emplace(&sym, false);
  if (const auto writers = state_writers_.find(&sym); fresh && writers != state_writers_.end() && writers->second.size() > 1) {
    const auto first = event_list(*writers->second.front());
    it->second = std::ranges::any_of(writers->second, [&](const auto* pbs) { return event_list(*pbs) != first; });
  }
  return it->second;
}

// Is a latch the only state of this variable?
bool Slang_context::is_latch_only(const slang::ast::Symbol& sym) const {
  const auto writers = state_writers_.find(&sym);
  return latch_syms_.contains(&sym)
         && (writers == state_writers_.end() || std::ranges::none_of(writers->second, [](const auto* pbs) { return edge_trigger_count(*pbs) > 0; }));
}

// Does anything see the state of this variable? Not that of a temporary: each
// process that writes it sees only what it wrote itself, and nothing else
// reads it.
bool Slang_context::state_is_read(const slang::ast::ValueSymbol& sym) {
  if (input_syms_.contains(&sym) || output_syms_.contains(&sym)) {
    return true;
  }
  const auto* home = sym.getParentScope();
  while (home != nullptr && home->asSymbol().kind != SymbolKind::InstanceBody) {
    home = home->asSymbol().getParentScope();
  }
  if (home == nullptr || &home->asSymbol() != body_) {
    return true;  // of an interface
  }
  if (const auto it = xmr_exports_.find(body_);
      it != xmr_exports_.end() && std::ranges::any_of(it->second, [&](const auto& path) { return path.find(sym.name) != std::string::npos; })) {
    return true;  // read by hierarchical name
  }
  const auto& writers = state_writers_.at(&sym);
  if (std::ranges::any_of(writers, [&](const auto* pbs) {
        const auto& bits = drive_bits(*pbs, sym);
        return !bits.reads.empty() || !bits.scans.empty();
      })) {
    return true;
  }
  if (!references_) {
    references_.emplace();
    const slang::ast::Symbol* in = nullptr;  // the process, if any
    auto visitor = slang::ast::makeVisitor(
        [&](auto& self, const slang::ast::ProceduralBlockSymbol& pbs) {
          in = &pbs;
          self.visitDefault(pbs);
          in = nullptr;
        },
        [&](auto& self, const slang::ast::InstanceSymbol& inst) {
          for (const auto* conn : inst.getPortConnections()) {
            if (const auto* expr = conn->getExpression()) {
              expr->visit(self);
            }
          }
        },
        [&](auto&, const slang::ast::ValueExpressionBase& value) { (*references_)[&value.symbol].insert(in); });
    for (const auto& member : body_->members()) {
      member.visit(visitor);
    }
  }
  const auto users = references_->find(&sym);
  return users != references_->end()
         && std::ranges::any_of(users->second, [&](const auto* user) { return user == nullptr || std::ranges::find(writers, user) == writers.end(); });
}

// Find the variables with several kinds of driver (see split_state_).
void Slang_context::split_mixed_state() {
  struct Writer {
    const slang::ast::ProceduralBlockSymbol* pbs;
    const Drive_bits* bits;
    size_t group;
  };
  for (const auto* sym : emit_ordered(reg_syms_)) {
    const auto& vs = sym->as<slang::ast::ValueSymbol>();
    const auto& ty = vs.getType();
    const bool array = ty.getCanonicalType().isUnpackedArray();
    const bool latch = latch_syms_.contains(sym);
    const auto wit = state_writers_.find(sym);
    static const std::vector<const slang::ast::ProceduralBlockSymbol*> kNone;
    const auto& writers = wit == state_writers_.end() ? kNone : wit->second;
    // A memory has no port for a latch, and none for what one of several processes writes with `=`.
    const bool several_blocking = writers.size() > 1 && blocking_state_syms_.contains(sym);
    if (latch || several_blocking) {
      packed_mem_regs_.erase(sym);
    }

    Bit_ranges comb;  // written by combinational drivers at constant positions
    bool has_comb = false;
    bool constants = true;
    if (const auto drivers = comb_writers_.find(sym); drivers != comb_writers_.end()) {
      for (const auto* driver : drivers->second) {
        const auto& bits = drive_bits(*driver, vs);
        if (!bits.written().empty()) {
          has_comb = true;
          constants = constants && constant_entries_.contains(driver);
          comb.add(bits.fixed);
        }
      }
    }
    // A constant entry (the zero register of a register file) is not late when
    // it is stored, so it stays a memory with one more write port. That port
    // has no place next to power-on contents, a reset arm or a blocking write.
    if (has_comb && constants && !latch && !options_.flatten_state_arrays && !mem_init_vals_.contains(sym) && !blocking_state_syms_.contains(sym)
        && std::ranges::none_of(writers, [](const auto* pbs) { return edge_trigger_count(*pbs) > 1; })) {
      has_comb = false;
    }

    // Would one latch for all that the process writes hold bits that it does not write, on some path or on any? They
    // would load what they have while it is open.
    const auto uneven = [&](const slang::ast::ProceduralBlockSymbol& pbs) {
      const auto& bits = drive_bits(pbs, vs);
      if (!latch || edge_trigger_count(pbs) != 0 || !bits.placed() || !bit_layout_type(ty) || struct_var_info_.contains(sym)) {
        return false;
      }
      const auto span = static_cast<int64_t>(tinfo(ty).bits);
      const bool alone = !has_comb && writers.size() == 1;  // the latch is the whole variable
      const auto written = bits.written();
      const bool gaps = written.at.size() > 1 || (alone && !written.covers(0, span));
      // A write to a part of a signed latch extends the sign of the whole again.
      const bool refits = tinfo(ty).is_signed && bits.edges.size() > 2;
      if (!bits.uneven() && !gaps && !refits) {
        return false;
      }
      const auto* stmt = &open_statement(pbs.getBody());
      while (const auto* gate = latch_gate(*stmt)) {
        stmt = &open_statement(gate->ifTrue);
      }
      const auto drives = statement_bits(*stmt);
      const auto open = drives.find(&vs);
      return open != drives.end() && !open->second.always.covers(open->second.written());
    };
    const bool lanes = std::ranges::any_of(writers, [&](const auto* pbs) { return uneven(*pbs); });

    // One group for each register: the processes with the same events, and those that write the same bits.
    std::vector<Writer> live;
    std::vector<size_t> root;
    const auto find = [&](size_t i) {
      while (root[i] != i) {
        i = root[i] = root[root[i]];
      }
      return i;
    };
    const auto join = [&](size_t a, size_t b) {
      a = find(a);
      b = find(b);
      root[std::max(a, b)] = std::min(a, b);
    };
    std::vector<std::vector<std::string>> events;  // of each group before the overlaps join them
    std::vector<size_t> groups;                    // the ones that are left
    const bool memory = is_memory_array(vs) && !options_.flatten_state_arrays && !latch && !several_blocking;
    const bool analyze = has_comb || lanes || (writers.size() > 1 && !memory && !bit_regs_.contains(sym));  // each port of a memory has its own clock
    if (analyze) {
      std::map<std::vector<std::string>, size_t> known;
      for (const auto* pbs : writers) {
        const auto& bits = drive_bits(*pbs, vs);
        if (bits.written().empty()) {
          state_part_of_[{sym, pbs}] = -1;
          continue;
        }
        auto list = event_list(*pbs);
        const auto [it, fresh] = known.try_emplace(list, events.size());
        if (fresh) {
          root.push_back(events.size());
          events.push_back(std::move(list));
        }
        live.push_back({pbs, &bits, it->second});
      }
      if (events.size() > 1) {
        std::vector<std::tuple<int64_t, int64_t, size_t>> spans;
        for (const auto& w : live) {
          for (const auto& [lo, hi] : w.bits->written().at) {
            spans.emplace_back(lo, hi, w.group);
          }
        }
        std::ranges::sort(spans);
        int64_t reach = 0;
        size_t last = 0;
        for (const auto& [lo, hi, group] : spans) {
          if (lo < reach) {
            join(last, group);
          }
          if (hi > reach) {
            reach = hi;
            last = group;
          }
        }
      }
      for (size_t i = 0; i < root.size(); ++i) {
        if (find(i) == i) {
          groups.push_back(i);
        }
      }
      // Processes that write the same bits have one clock; one of them may have a reset too.
      std::vector<const std::vector<std::string>*> least(events.size(), nullptr);
      bool one_clock = true;
      for (size_t i = 0; i < events.size(); ++i) {
        auto& shortest = least[find(i)];
        if (shortest == nullptr || events[i].size() < shortest->size()) {
          shortest = &events[i];
        }
      }
      for (size_t i = 0; i < events.size(); ++i) {
        one_clock = one_clock && std::ranges::includes(events[i], *least[find(i)]);
      }
      // A register file in a packed array stays a memory, with a clock for each write port.
      if (!one_clock && !has_comb && packed_mem_regs_.contains(sym) && !blocking_state_syms_.contains(sym)
          && std::ranges::none_of(writers, [](const auto* pbs) { return edge_trigger_count(*pbs) != 1; })) {
        port_clock_regs_.insert(sym);
        continue;
      }
      if (!one_clock) {
        if (has_comb || state_is_read(vs)) {
          emit_unsupported(vs.location, "multiple-clock-drivers",
                           absl::StrCat("the same bits of '", vs.name, "' are written on different clocks or by several latches"),
                           "give the bits that each of them writes a variable of their own");
          continue;
        }
        // A temporary of each process: its register is dead.
        if (!array && several_blocking) {
          for (const auto* pbs : writers) {
            state_part_of_[{sym, pbs}] = -1;
          }
          continue;
        }
        groups.resize(1);
      }
    }

    const bool flat = array && (latch || several_blocking);
    if (!has_comb && groups.size() < 2 && !flat && !lanes) {
      continue;
    }
    if (mem_init_images_.contains(sym)) {
      emit_unsupported(vs.location, "readmem-mixed-drivers", absl::StrCat("the preloaded memory '", vs.name, "' has a driver other than one clock"));
      continue;
    }
    if (bit_regs_.contains(sym)) {
      emit_unsupported(vs.location, "mixed-bit-clock-drivers", "a vector with bit-selected clocks cannot also have combinational drivers");
      continue;
    }
    if (!bit_layout_type(ty) || struct_var_info_.contains(sym)) {
      emit_unsupported(vs.location, "mixed-drivers", absl::StrCat("'", vs.name, "' has a latch or several kinds of driver, and no bit layout"));
      continue;
    }
    const int64_t total = tinfo(ty).bits;
    if (total > kMaxFlatArrayBits) {
      emit_unsupported(vs.location, "mixed-drivers", absl::StrCat("'", vs.name, "' has a latch or several kinds of driver, and more than 2^20 bits"),
                       "give the entries with another driver a variable of their own");
      continue;
    }
    if (array) {
      flat_array_syms_.insert(sym);
      flat_port_syms_.erase(sym);
      mem_info_.erase(sym);
      settle_flat_contents(vs);
    }
    if (!has_comb && groups.size() < 2 && !lanes) {
      continue;  // one register holds all of it
    }
    packed_mem_regs_.erase(sym);
    if (!array) {
      settle_flat_contents(vs);
    }
    absl::flat_hash_map<size_t, int> part_of;
    std::vector<State_part> parts(groups.size());
    for (const auto& w : live) {
      const auto [it, fresh] = part_of.try_emplace(find(w.group), static_cast<int>(part_of.size()));
      auto& part = parts[static_cast<size_t>(it->second)];
      state_part_of_[{sym, w.pbs}] = it->second;
      const auto written = w.bits->written();
      const auto lo = written.at.begin()->first;
      const auto hi = written.at.rbegin()->second;
      if (fresh) {
        part.latch = edge_trigger_count(*w.pbs) == 0;
        part.lo = lo;
        part.bits = hi - lo;
      } else {
        const auto end = std::max(part.lo + part.bits, hi);
        part.lo = std::min(part.lo, lo);
        part.bits = end - part.lo;
      }
      part.procs.push_back(w.pbs);
      auto moving = w.bits->moving;
      moving.remove(comb);  // a runtime position is never that of an entry with another driver
      part.owned.add(moving);
      part.owned.add(w.bits->fixed);
    }
    for (const auto& w : live) {
      const auto first = static_cast<size_t>(state_part_of_.at({sym, w.pbs}));
      if (!uneven(*w.pbs) || parts[first].procs.size() != 1) {
        continue;
      }
      std::vector<int> others;
      const auto add_lane = [&](int64_t lo, int64_t hi, bool is_first) {
        if (!is_first) {
          others.push_back(static_cast<int>(parts.size()));
          parts.push_back({.procs = {w.pbs}, .latch = true});
        }
        auto& part = is_first ? parts[first] : parts.back();
        part.lo = lo;
        part.bits = hi - lo;
        part.owned = {};
        part.owned.add(lo, hi);
      };
      bool is_first = true;
      const auto written = parts[first].owned;
      for (const auto& [lo, hi] : written.at) {
        auto from = lo;
        for (auto edge = w.bits->edges.upper_bound(lo); from < hi; ++edge) {
          const auto to = edge == w.bits->edges.end() ? hi : std::min(hi, *edge);
          add_lane(from, to, std::exchange(is_first, false));
          from = to;
        }
      }
      latch_lanes_[{sym, w.pbs}] = std::move(others);
    }
    // Named by position, not by the order of the processes: LEC pairs state by name.
    std::vector<State_part*> by_position;
    for (auto& part : parts) {
      by_position.push_back(&part);
    }
    std::ranges::stable_sort(by_position, {}, &State_part::lo);
    for (auto* part : by_position) {
      part->net = suffixed_ref_of(lname_of(vs), "___q");
    }
    split_state_.emplace(sym, std::move(parts));
  }
}

// The power-on contents of an array that is one flat value. A bit that no
// `initial` gives a value is unknown.
void Slang_context::settle_flat_contents(const slang::ast::ValueSymbol& sym) {
  const auto contents = mem_init_vals_.find(&sym);
  if (contents == mem_init_vals_.end()) {
    return;
  }
  const auto vals = std::move(contents->second);
  mem_init_vals_.erase(contents);
  struct Dim {
    int64_t width;
    bool descending;
  };
  std::vector<Dim> dims;
  const auto* elem = &sym.getType().getCanonicalType();
  while (elem->kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
    const auto& arr = elem->as<slang::ast::FixedSizeUnpackedArrayType>();
    dims.push_back({static_cast<int64_t>(arr.range.width()), arr.range.isDescending()});
    elem = &arr.elementType.getCanonicalType();
  }
  if (dims.empty()) {
    const auto& arr = elem->as<slang::ast::PackedArrayType>();
    dims.push_back({static_cast<int64_t>(arr.range.width()), arr.range.isDescending()});
    elem = &arr.elementType.getCanonicalType();
  }
  int64_t total = 1;
  for (const auto& d : dims) {
    total *= d.width;
  }
  const auto width = static_cast<slang::bitwidth_t>(tinfo(*elem).bits);
  std::vector<slang::SVInt> lanes(static_cast<size_t>(total), slang::SVInt::createFillX(width, false));  // most significant first
  bool some = false;
  for (const auto& [entry, value] : vals) {
    // Verilog puts the leftmost element of a dimension in the high bits.
    int64_t lane = 0;
    int64_t stride = 1;
    int64_t rest = entry;
    for (auto d = dims.rbegin(); d != dims.rend(); ++d) {
      const int64_t digit = rest % d->width;
      lane += (d->descending ? d->width - 1 - digit : digit) * stride;
      rest /= d->width;
      stride *= d->width;
    }
    lanes[static_cast<size_t>(lane)] = value.resize(width);
    some = some || value.countXs() + value.countZs() < value.getBitWidth();
  }
  if (!some || is_latch_only(sym)) {
    array_decl_inits_.erase(&sym);  // reported as not kept
    return;
  }
  auto flat = slang::SVInt::concat(lanes);
  flat.setSigned(false);
  reg_init_vals_[&sym] = const_text(flat);
  flat_array_inits_.insert(&sym);
}

// Put a value of `total` bits together; `rest` gives what the pieces leave out.
std::string Slang_context::join_bits(std::vector<Placed_bits> pieces, int64_t total, const std::function<std::string(int64_t, int64_t)>& rest) {
  std::ranges::sort(pieces, {}, &Placed_bits::lo);
  std::vector<Lnast_builder::Concat_lane> lanes;
  int64_t at = 0;
  const auto fill = [&](int64_t to) {
    if (at < to) {
      lanes.push_back({rest(at, to), static_cast<int>(to - at)});
    }
  };
  for (auto& piece : pieces) {
    fill(piece.lo);
    lanes.push_back({std::move(piece.text), static_cast<int>(piece.hi - piece.lo)});
    at = piece.hi;
  }
  fill(total);
  if (lanes.size() == 1) {
    return lanes.front().value;
  }
  std::ranges::reverse(lanes);
  return builder_.create_concat_stmts(lanes);
}

// What the bits of a split variable are before its combinational drivers: the
// registers, and for a bit nothing clocked writes its power-on value.
std::string Slang_context::state_value(const slang::ast::ValueSymbol& sym) {
  const auto ti = tinfo(sym.getType());
  std::vector<Placed_bits> pieces;
  for (const auto& part : split_state_.at(&sym)) {
    for (const auto& [lo, hi] : part.owned.at) {
      pieces.push_back({lo, hi, hi - lo == part.bits ? part.net : extract_field(part.net, lo - part.lo, static_cast<int>(hi - lo))});
    }
  }
  const auto text = reg_init_vals_.find(&sym);
  const auto contents = Dlop::from_pyrope(text == reg_init_vals_.end() ? std::string_view{"0"} : std::string_view{text->second});
  const auto value = join_bits(std::move(pieces), ti.bits, [&](int64_t lo, int64_t hi) {
    return text == reg_init_vals_.end() ? unknown_text(static_cast<int>(hi - lo))
                                        : std::string(contents->get_mask_op_opt(static_cast<int>(lo), static_cast<int>(hi))->to_pyrope());
  });
  return fit_wrap(value, ti.bits, ti.is_signed);
}

// The power-on values of the registers of a split variable. One with a reset
// powers on with its reset value (see emit_reg_reset_attrs).
void Slang_context::emit_split_inits(const slang::ast::ValueSymbol& sym) {
  const auto contents = Dlop::from_pyrope(reg_init_vals_.at(&sym));
  const auto slice = [&](int64_t lo, int64_t hi) { return std::string(contents->get_mask_op_opt(static_cast<int>(lo), static_cast<int>(hi))->to_pyrope()); };
  for (const auto& part : split_state_.at(&sym)) {
    if (part.has_reset) {
      continue;
    }
    bool some = false;
    bool all = true;
    for (const auto& [lo, hi] : part.owned.at) {
      const auto text = slice(lo, hi);
      const auto unknown = std::ranges::count(text, '?');
      all = all && unknown == 0;
      some = some || unknown < hi - lo;
    }
    if (!some) {
      continue;
    }
    if (part.latch || !all) {
      emit_warning(slang::SourceRange(sym.location, sym.location), "initial-ignored", "unsupported",
                   absl::StrCat("the power-on value of some bits of '", sym.name,
                                "' is not kept: ", part.latch ? "they are a latch" : "other bits of their register have none"));
      continue;
    }
    auto text = slice(part.lo, part.lo + part.bits);
    if (text.starts_with("0ub")) {
      std::ranges::replace(text, '?', '0');  // bits that belong to another driver
    }
    auto& ln = *builder_.lnast;
    for (const auto& [key, value] : {
             std::pair<std::string_view, std::string_view>{  "initial",    text},
              {"reset_pin", "false"}
    }) {
      const auto attr = builder_.add_child(Lnast_ntype::create_attr_set());
      ln.add_child(attr, Lnast_node::create_ref(part.net));
      ln.add_child(attr, Lnast_node::create_const(key));
      ln.add_child(attr, Lnast_node::create_const(value));
    }
  }
}

// A packed array that is not lowered as a memory has no per-entry contents:
// its value is one flat power-on constant (a register) or simply its value (a
// table nothing drives). Every bit must be specified, because a flat value has
// no "unspecified" part; an incomplete one is dropped and reported.
void Slang_context::settle_packed_array_contents() {
  // Entry writes fill an array of any size.
  std::vector<const slang::ast::Symbol*> too_large;
  for (const auto& [sym, vals] : mem_init_vals_) {
    if (const auto* var = sym->as_if<slang::ast::ValueSymbol>(); var != nullptr && !vals.empty() && !carries_contents(var->getType())) {
      too_large.push_back(sym);
    }
  }
  std::ranges::sort(too_large, {}, [](const auto* sym) { return sym->location; });
  for (const auto* sym : too_large) {
    mem_init_vals_.erase(sym);
    emit_warning(slang::SourceRange(sym->location, sym->location), "initial-ignored", "unsupported",
                 absl::StrCat("the power-on contents of '", sym->name, "' are not kept: the array has more than 2^20 bits"));
  }
  // Writes of nothing but x specify nothing.
  absl::erase_if(mem_init_vals_, [](const auto& contents) {
    return std::all_of(contents.second.begin(), contents.second.end(),
                       [](const auto& kv) { return kv.second.countXs() + kv.second.countZs() == kv.second.getBitWidth(); });
  });
  for (const auto& [asym, vals] : mem_init_vals_) {
    const auto* sym = asym->as_if<slang::ast::ValueSymbol>();
    int64_t n = 0;
    int64_t lower = 0;
    int w = 0;
    bool sg = false;
    if (sym == nullptr || packed_mem_regs_.contains(sym) || !is_packed_2d_array(sym->getType(), n, w, sg, lower) || !keeps_power_on_contents(*sym)) {
      continue;
    }
    if (static_cast<int64_t>(vals.size()) != n || std::any_of(vals.begin(), vals.end(), [](const auto& kv) { return kv.second.hasUnknown(); })) {
      array_decl_inits_.erase(sym);
      continue;
    }
    std::vector<slang::SVInt> lanes;  // most significant first
    lanes.reserve(vals.size());
    for (const auto& [k, v] : vals) {
      lanes.push_back(v.resize(static_cast<slang::bitwidth_t>(w)));
    }
    if (sym->getType().getCanonicalType().as<slang::ast::PackedArrayType>().range.isDescending()) {
      std::reverse(lanes.begin(), lanes.end());
    }
    auto flat = slang::SVInt::concat(lanes);
    flat.setSigned(sym->getType().isSigned());
    if (reg_syms_.contains(sym)) {
      reg_init_vals_[sym] = const_text(flat);
    } else {
      undriven_init_[sym] = const_text(flat);
    }
    flat_array_inits_.insert(sym);
  }
}

// Is this combinational array one that declare_unpacked does not turn into a flat bus?
bool Slang_context::keeps_array_form(const slang::ast::ValueSymbol& sym) const {
  const auto& arr = sym.getType().getCanonicalType().as<slang::ast::FixedSizeUnpackedArrayType>();
  return !reg_syms_.contains(&sym) && !flat_port_syms_.contains(&sym) && !mem_init_vals_.contains(&sym) && !mem_init_images_.contains(&sym)
         && (arr.elementType.getCanonicalType().isUnpackedArray() || sym.getType().getBitstreamWidth() > kMaxFlatBusBits);
}

bool Slang_context::declare_unpacked(const slang::ast::ValueSymbol& sym, bool is_reg) {
  const auto& ct = sym.getType().getCanonicalType();
  if (ct.kind != slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
    emit_unsupported(sym.location, "unsupported-array-kind", std::string("array '") + std::string(sym.name) + "' is not a fixed-size unpacked array");
    return false;
  }
  const auto& arr = ct.as<slang::ast::FixedSizeUnpackedArrayType>();
  // Peel every unpacked dim (outermost first): a multi-dim `T m [A][B]`
  // linearizes to a 1-D memory of A*B elements of T (row-major, innermost dim
  // contiguous); access sites fold the full `m[i][j]` selector chain into one
  // linear index (build_unpacked_address).
  std::vector<Mem_info::Dim> dims;
  const slang::ast::Type* ep = &ct;
  while (ep->getCanonicalType().kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
    const auto& a = ep->getCanonicalType().as<slang::ast::FixedSizeUnpackedArrayType>();
    dims.push_back({a.range.lower(), static_cast<int64_t>(a.range.width()), a.range.isDescending()});
    ep = &a.elementType;
  }
  const auto& elem = ep->getCanonicalType();
  if (!elem.isIntegral()) {
    emit_unsupported(sym.location, "unsupported-mem-element", std::string("memory '") + std::string(sym.name) + "' has a non-integral element type");
    return false;
  }
  int64_t total = 1;
  for (const auto& d : dims) {
    total *= d.width;
  }
  auto ei = tinfo(elem);

  // Flatten a combinational array to a packed bus. This preserves X in each
  // undriven Verilog-net element, aggregate sub-writes compose through set_mask,
  // and flat_port_read/write implement dynamic element access with shifts.
  const int64_t flat_bits = static_cast<int64_t>(ei.bits) * total;
  const bool has_init = [&] {
    auto it = mem_init_vals_.find(&sym);
    return it != mem_init_vals_.end() && !it->second.empty();
  }();
  // Flatten combinational arrays to one packed accumulator so partial writes
  // compose without inferring state. Stateful unpacked arrays stay native
  // memories regardless of whether their selectors happen to be constant:
  // selector constness is a synthesis optimization, while preserving the
  // aggregate identity is required by whole-array read_all/update semantics and
  // by Verilog -> Pyrope state correspondence. Multi-dimensional arrays always
  // take the linearized memory path.
  const bool flat_io_port = flat_port_syms_.contains(&sym);
  if (flat_io_port && mem_init_images_.contains(&sym)) {
    emit_unsupported(sym.location, "readmem-array-port", "file preload requires a local memory, not a flattened array port");
    return false;
  }
  const bool static_state = is_reg && !has_init && options_.flatten_state_arrays;
  if (dims.size() == 1 && (flat_io_port || static_state || (!is_reg && !has_init)) && flat_bits > 0 && flat_bits <= kMaxFlatBusBits) {
    // A flat IO port reaches here even WITH power-on contents. A registered
    // one carries them as the flat register's power-on value, which needs
    // every bit (see settle_packed_array_contents).
    const bool every_bit
        = has_init && static_cast<int64_t>(mem_init_vals_.at(&sym).size()) == total
          && std::none_of(mem_init_vals_.at(&sym).begin(), mem_init_vals_.at(&sym).end(), [](const auto& kv) { return kv.second.hasUnknown(); });
    if (every_bit && is_reg) {
      reg_init_vals_[&sym] = packed_mem_contents(mem_init_vals_.at(&sym), total, ei.bits, /*reversed=*/!arr.range.isDescending());
      reg_init_applied_.insert(&sym);
    } else if (has_init) {
      emit_warning(slang::SourceRange(sym.location, sym.location), "mem-init-ignored", "unsupported",
                   std::string("power-on contents of flattened array port '") + std::string(sym.name) + "' are ignored");
    }
    Mem_info fmi;
    fmi.lower = arr.range.lower();
    fmi.upper = arr.range.upper();
    fmi.descending = arr.range.isDescending();
    fmi.elem_bits = ei.bits;
    fmi.elem_signed = ei.is_signed;
    fmi.size = arr.range.width();
    mem_info_.insert_or_assign(&sym, fmi);
    mem_syms_.insert(&sym);
    flat_port_syms_.insert(&sym);  // reuse the flat bit-slice get/set machinery
    auto name = lname_of(sym);
    set_pending_loc(sym.location);
    if (is_reg) {
      // A packed REG bus: unwritten bits hold (reg), set_mask writes compose in
      // program order (later overrides win) — matching yosys-slang's flops+mux.
      // No reset (the soomrv const-indexed reg banks reset explicitly in-body).
      builder_.create_declare_stmts(name, "reg", mask_text(static_cast<int>(flat_bits)), "0", "nil");
    } else {
      // An unpacked combinational array is a bundle of Verilog nets. Bits with
      // no driver are X, not zero. Keep it as one packed accumulator (dynamic
      // element access is the flat_port shift/mask path) and poison every bit;
      // the element stores below replace only the bits they actually drive.
      // Declared width + the `0b?` fill, not a flat_bits-long
      // run of `?` (these buses reach 1024 bits). Same value either way.
      builder_.create_declare_stmts(name, "mut", int_max_str(static_cast<int>(flat_bits), false), int_min_str(static_cast<int>(flat_bits), false), "0b?");
    }
    clear_pending_loc();
    return true;
  }

  // A constant table is read only, so its struct elements need no field stores:
  // it takes the plain vector path below, which carries the contents as the
  // array's initializer.
  const bool constant_table = has_init && !is_reg && module_writes(sym) == nullptr;
  // STRUCT-element memory -> a TUPLE-typed memory `reg mem:[N]T`. The reader
  // emits a `type T=(...)` region + a `comp_type_array(ref T,[N])` declare;
  // upass.detuple splits it into per-field scalar memories `mem.field:[N]w`.
  // Every element access (field, and decomposed whole-element) lowers to
  // field-level tuple ops, so detuple only ever sees field-level ops.
  if (elem.isStruct() && !constant_table) {
    const auto& st = elem.as<slang::ast::PackedStructType>();
    Mem_info mi;
    mi.lower = arr.range.lower();
    mi.upper = arr.range.upper();
    mi.descending = arr.range.isDescending();
    mi.elem_bits = ei.bits;
    mi.elem_signed = false;
    mi.size = total;
    mi.dims = dims;
    mi.is_tuple = true;
    mi.type_name = tuple_type_name(elem);
    for (const auto& f : st.membersOfType<slang::ast::FieldSymbol>()) {
      auto fi = tinfo(f.getType());
      mi.fields.push_back({std::string(f.name), static_cast<int64_t>(f.bitOffset), fi.bits, fi.is_signed});
    }
    // insert_or_assign, NOT emplace: emit_module_io already registered a flat
    // Mem_info for every unpacked-array PORT, and emplace would silently keep
    // that record -- `rec` below would then drive emit_tuple_typedef from a
    // descriptor with no fields and is_tuple=false.
    mem_info_.insert_or_assign(&sym, mi);
    mem_syms_.insert(&sym);

    const auto& rec = mem_info_.at(&sym);
    auto name = lname_of(sym);
    auto& ln = *builder_.lnast;
    set_pending_loc(sym.location);
    emit_tuple_typedef(rec);
    // Verilog nonblocking memory reads see the committed contents, i.e. NO
    // read forwards any write AND the value is DEFINED: ordering="old" (an
    // all-zeros `fwd` matrix and an all-zeros `undef` matrix). NOT
    // ordering="none" — that now means the collision window is UNDEFINED (x),
    // which would make every imported memory a formal don't-care. The reader
    // cannot use the ordering="program" default either, because it emits
    // memory reads AFTER the writes in LNAST order, which program order
    // would (correctly, for Pyrope source) forward. detuple does
    // not split attr_set, so emit the attr on each post-split `mem.field` name
    // directly (it lands before the per-field declares detuple synthesizes).
    if (is_reg) {
      auto field_attr = [&](const Mem_info::Field& f, std::string_view key, std::string_view value) {
        auto aidx = builder_.add_child(Lnast_ntype::create_attr_set());
        ln.add_child(aidx, Lnast_node::create_ref(absl::StrCat(name, ".", f.name)));
        ln.add_child(aidx, Lnast_node::create_const(key));
        ln.add_child(aidx, Lnast_node::create_const(value));
      };
      for (const auto& f : rec.fields) {
        field_attr(f, "ordering", "\"old\"");
        if (has_init) {  // power-on contents, as on a plain memory below: each field memory takes its slice
          std::map<int64_t, slang::SVInt> part;
          for (const auto& [k, v] : mem_init_vals_.at(&sym)) {
            part.emplace(k, v.resize(static_cast<slang::bitwidth_t>(ei.bits)).slice(static_cast<int32_t>(f.off) + f.bits - 1, static_cast<int32_t>(f.off)));
          }
          field_attr(f, "initial", packed_mem_contents(part, rec.size, f.bits));
        }
      }
    }
    auto didx = builder_.add_child(Lnast_ntype::create_declare());
    ln.add_child(didx, Lnast_node::create_ref(name));
    auto tidx = ln.add_child(didx, Lnast_ntype::create_comp_type_array());
    ln.add_child(tidx, Lnast_node::create_ref(rec.type_name));
    ln.add_child(tidx, Lnast_node::create_const(absl::StrCat("[", rec.size, "]")));
    ln.add_child(didx, Lnast_node::create_const(is_reg ? "reg" : "mut"));
    ln.add_child(didx, Lnast_node::create_const("nil"));
    clear_pending_loc();
    return true;
  }

  Mem_info mi;
  mi.lower = arr.range.lower();
  mi.upper = arr.range.upper();
  mi.descending = arr.range.isDescending();
  mi.elem_bits = ei.bits;
  mi.elem_signed = ei.is_signed;
  mi.size = total;
  mi.dims = dims;
  mem_info_.insert_or_assign(&sym, mi);  // see the note on the struct branch above
  mem_syms_.insert(&sym);

  auto name = lname_of(sym);
  auto& ln = *builder_.lnast;
  set_pending_loc(sym.location);
  if (is_reg) {
    auto aidx = builder_.add_child(Lnast_ntype::create_attr_set());
    ln.add_child(aidx, Lnast_node::create_ref(name));
    ln.add_child(aidx, Lnast_node::create_const("ordering"));
    ln.add_child(aidx, Lnast_node::create_const("\"old\""));
  }
  auto didx = builder_.add_child(Lnast_ntype::create_declare());
  ln.add_child(didx, Lnast_node::create_ref(name));
  auto tidx = ln.add_child(didx, Lnast_ntype::create_comp_type_array());
  emit_prim_type_int(tidx, ei.bits, ei.is_signed);
  ln.add_child(tidx, Lnast_node::create_const(absl::StrCat("[", mi.size, "]")));
  ln.add_child(didx, Lnast_node::create_const(is_reg ? "reg" : "mut"));
  // Power-on contents from an `initial` block. On a REGISTER array they are
  // NOT its declaration initializer: that is the reset value too (docs
  // 08-memories), so re-reading lhd's own `initial` block would mint a reset
  // the source never had. They ride `initial=<packed contents>` next to
  // `= nil` instead -- power-on contents only, no reset bound. A combinational
  // array has no reset, so its contents stay the initializer: a uniform fill
  // is a scalar broadcast (`= 3`), a per-entry fill a tuple literal
  // (`= (1,2,3,4)`), index order with un-written entries defaulting to 0. A
  // `$readmem` image is a startup command, never a reset value.
  if (auto image = mem_init_images_.find(&sym); image != mem_init_images_.end()) {
    ln.add_child(didx, Lnast_node::create_const(Dlop::create_string(image->second)->to_pyrope()));
  } else if (auto iit = mem_init_vals_.find(&sym); iit != mem_init_vals_.end() && !iit->second.empty() && is_reg) {
    auto aidx = builder_.add_child(Lnast_ntype::create_attr_set());
    ln.add_child(aidx, Lnast_node::create_ref(name));
    ln.add_child(aidx, Lnast_node::create_const("initial"));
    ln.add_child(aidx, Lnast_node::create_const(packed_mem_contents(iit->second, mi.size, ei.bits)));
    mem_decl_init_.insert_or_assign(&sym, ln.add_child(didx, Lnast_node::create_const("nil")));
  } else if (iit != mem_init_vals_.end() && !iit->second.empty()) {
    const auto& vals = iit->second;
    const auto text = [](slang::SVInt v) {  // an unspecified bit is 0, like an unspecified entry
      v.flattenUnknowns();
      return const_text(v);
    };
    const bool uniform = std::all_of(vals.begin(), vals.end(), [&](const auto& kv) { return exactlyEqual(kv.second, vals.begin()->second); });
    // Every entry written, none outside [0, size): the map's keys are sorted
    // and unique, so its size and its two ends say so.
    const bool every = static_cast<int64_t>(vals.size()) == mi.size && vals.begin()->first == 0 && vals.rbegin()->first == mi.size - 1;
    if (uniform && every) {
      ln.add_child(didx, Lnast_node::create_const(text(vals.begin()->second)));
    } else {
      auto vidx = ln.add_child(didx, Lnast_ntype::create_tuple_add());
      for (int64_t k = 0; k < mi.size; ++k) {
        auto vit = vals.find(k);
        ln.add_child(vidx, Lnast_node::create_const(vit != vals.end() ? text(vit->second) : "0"));
      }
    }
  } else if (is_reg) {
    mem_decl_init_.insert_or_assign(&sym, ln.add_child(didx, Lnast_node::create_const("nil")));  // no power-on contents
  } else {
    // A COMBINATIONAL linearized array (a multi-dimensional one; the flat branch
    // above took every 1-D case) is aggregate storage with no power-on value, so
    // its declare carries no initializer -- and tolg then scalar-replaces it into
    // a packed bus whose FIRST element store has no base to set_mask onto ("array
    // '…' is written before it has an initializer"). Seed it exactly the way the
    // Pyrope frontend does, with a separate whole-array store. The store must NOT
    // become a declare child -- that flips tolg to the Memory representation,
    // which a partial element write cannot use.
    //
    // The seed value is written `0sb?`, but it lands as a ZERO: tolg's
    // whole-array store maps `nil`/`0sb?` to integer 0 and broadcasts it
    // (upass_tolg.cpp, the array_scalar_views_ branch). So an element nobody
    // drives reads 0 here, where the 1-D flat branch above -- which puts the
    // poison on the DECLARE, a shape the packed-bus store has no equivalent of
    // -- keeps it X. That is an X-fidelity gap, not a wrong value: it can only
    // make the emitted design MORE defined than the Verilog source.
    auto sidx = builder_.add_child(Lnast_ntype::create_store());
    ln.add_child(sidx, Lnast_node::create_ref(name));
    ln.add_child(sidx, Lnast_node::create_const("0sb?"));
  }
  clear_pending_loc();
  return true;
}

// Stable per-module name for a struct element type (keyed by the canonical type
// pointer so two memories of the same struct reuse one typedef). Uses the SV
// type name when present; synthesizes a unique one for anonymous structs.
std::string Slang_context::tuple_type_name(const slang::ast::Type& elem) {
  auto [it, ins] = tuple_type_names_.try_emplace(&elem, std::string{});
  if (ins) {
    std::string n{elem.name};
    if (n.empty()) {
      // Synthesized name for an anonymous struct element. Must NOT start with
      // `__` (reserved for compiler temps; upass.bundle asserts on it) and must
      // not collide with a user identifier — capitalized `Styp_` is type-like.
      n = absl::StrCat("Styp_", tuple_type_names_.size());
    }
    it->second = std::move(n);
  }
  return it->second;
}

// Emit a `type T=(...)` region (once per type per module) in the no-default form
// upass.detuple's resolve_one_type recognizes:
//   declare(ref T, prim_type_none, const 'type')
//   type_spec(ref field, prim_type_int(max,min))            // one per field
//   tuple_add(ref Ttemp, ref field0, ref field1, …)         // field order
//   store(ref T, ref Ttemp)                                 // region terminator
void Slang_context::emit_tuple_typedef(const Mem_info& mi) {
  if (!mi.is_tuple || mi.type_name.empty() || mi.fields.empty()) {
    return;
  }
  if (!emitted_tuple_types_.insert(mi.type_name).second) {
    return;  // already emitted in this module
  }
  auto& ln = *builder_.lnast;

  auto d = builder_.add_child(Lnast_ntype::create_declare());
  ln.add_child(d, Lnast_node::create_ref(mi.type_name));
  ln.add_child(d, Lnast_ntype::create_prim_type_none());
  ln.add_child(d, Lnast_node::create_const("type"));

  for (const auto& f : mi.fields) {
    auto ts = builder_.add_child(Lnast_ntype::create_type_spec());
    ln.add_child(ts, Lnast_node::create_ref(f.name));
    emit_prim_type_int(ts, f.bits, f.is_signed);
  }

  auto ttemp = builder_.create_lnast_tmp();
  auto ta = builder_.add_child(Lnast_ntype::create_tuple_add());
  ln.add_child(ta, Lnast_node::create_ref(ttemp));
  for (const auto& f : mi.fields) {
    ln.add_child(ta, Lnast_node::create_ref(f.name));
  }

  auto st = builder_.add_child(Lnast_ntype::create_store());
  ln.add_child(st, Lnast_node::create_ref(mi.type_name));
  ln.add_child(st, Lnast_node::create_ref(ttemp));
}

// A packed 2-D array `reg [N-1:0][W-1:0]` (W>1): canonical type is a
// PackedArrayType whose ELEMENT canonical type is itself an integral vector of
// width > 1. A 1-D packed vector `reg [W-1:0]` has a single-bit element (an
// element-select is a bit-select) — excluded. Reports N/W/sign/lower on hit.
bool Slang_context::is_packed_2d_array(const slang::ast::Type& type, int64_t& size, int& elem_bits, bool& elem_signed, int64_t& lower) {
  const auto& ct = type.getCanonicalType();
  if (!ct.isPackedArray() || ct.kind != slang::ast::SymbolKind::PackedArrayType) {
    return false;
  }
  const auto& pa = ct.as<slang::ast::PackedArrayType>();
  const auto& elem = pa.elementType.getCanonicalType();
  // The element must be a >1-bit integral value: a packed vector/array/struct.
  // (A struct element falls through too — but the regfile case is a plain
  // vector; struct-element packed arrays are rare and still bit-slice fine.)
  if (!elem.isIntegral() || elem.getBitWidth() <= 1) {
    return false;
  }
  size = pa.range.width();
  elem_bits = static_cast<int>(elem.getBitWidth());
  elem_signed = elem.isSigned();
  lower = pa.range.lower();
  return true;
}

// State regs declare once at module start, output regs included (ports sit
// in declared_ from the io emission, hence the dedicated reg_declared_ set).
void Slang_context::declare_reg(const slang::ast::ValueSymbol& sym) {
  if (plusarg_vars_.contains(&sym)) {
    return;
  }
  if (reg_declared_.contains(&sym)) {
    return;
  }
  emit_synth_marker(synth_attributes(body_->getCompilation().getAttributes(sym), 4), lname_of(sym));
  reg_declared_.insert(&sym);
  declared_.insert(&sym);

  // Packed values are normalized to bit zero. Keep the original numbering
  // for scalar register names without changing any select or data offset.
  int32_t packed_lsb = 0;
  const auto& canonical = sym.getType().getCanonicalType();
  if (canonical.kind == slang::ast::SymbolKind::PackedArrayType) {
    const auto& array = canonical.as<slang::ast::PackedArrayType>();
    if (array.elementType.isScalar() && array.range.lower() >= 0) {
      packed_lsb = array.range.isDescending() ? array.range.right : -array.range.right;
    }
  }

  if (auto it = bit_regs_.find(&sym); it != bit_regs_.end()) {
    const auto name = lname_of(sym);
    const auto ti = tinfo(sym.getType());
    auto initial = reg_init_vals_.find(&sym);
    auto packed_initial = initial == reg_init_vals_.end() ? Dlop::create_integer(0) : Dlop::from_pyrope(initial->second);
    // Same guard the struct-leaf reset split uses: from_pyrope/get_mask_op_opt
    // both answer a NULL spool_ptr on text they cannot parse or slice, and
    // dereferencing that is a crash, not a diagnostic.
    const bool splittable = packed_initial && !packed_initial->is_invalid();
    if (initial != reg_init_vals_.end() && !splittable) {
      emit_unsupported(sym.location, "unsupported-bit-clock-init", "could not split the power-on value across the register bits");
    }
    std::vector<Lnast_builder::Concat_lane> lanes;
    for (int bit = 0; bit < ti.bits; ++bit) {
      // Bit `bit` of the register, named by the bus-expansion standard
      // (core/bus_name.hpp): `q[bit]`, quoted as one identifier.
      auto leaf = suffixed_ref_of(name, livehd::bus_name::bit("", livehd::bus_name::declared_index(packed_lsb, bit)));
      it->second.push_back(leaf);
      builder_.create_declare_stmts(leaf, "reg", "1", "0", "nil");
      lanes.push_back({leaf, 1});
    }
    if (initial != reg_init_vals_.end() && splittable) {
      reg_init_applied_.insert(&sym);
    }
    // One read-only packed view preserves whole reads and output interfaces.
    // Writes go directly to the leaves and never rebind this view.
    if (!output_syms_.contains(&sym)) {
      builder_.create_declare_stmts(name, "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
    }
    std::reverse(lanes.begin(), lanes.end());
    auto packed = builder_.create_concat_stmts(lanes);
    builder_.create_assign_stmts(name, fit_wrap(packed, ti.bits, ti.is_signed));
    return;
  }

  // M7: a REG-driven bundle output port keeps its TUPLE io interface, but the
  // body's flop is a flat SHADOW reg (`<port>_q`): every body access of the
  // port symbol re-points to the shadow (today's flat output-reg lowering,
  // resets and all), and a per-field bridge drives the tuple leaves from the
  // shadow's q. The bundle_port_info_ entry is erased so body field accesses
  // route flat (bit-slices of the shadow) instead of tuple ops on the port.
  std::optional<Struct_info> bridge_si;
  std::string bridge_port;
  bool flat_bridge = false;
  auto mint_shadow = [&]() {
    bridge_port = lname_of(sym);
    sym_lname_[&sym] = unique_suffixed(bridge_port, "_q");
  };
  auto plain_name = [&]() {
    if (sym.name.empty() || std::isdigit(static_cast<unsigned char>(sym.name.front())) != 0) {
      return false;
    }
    for (const char c : sym.name) {
      if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_') {
        return false;
      }
    }
    return true;
  };
  if (auto bit = bundle_port_info_.find(&sym); bit != bundle_port_info_.end()) {
    bridge_si = std::move(bit->second);
    bundle_port_info_.erase(bit);
    mint_shadow();
  } else if (output_syms_.contains(&sym) && sym_lname_.contains(&sym) && !options_.struct_port_bundles && struct_port_bundle_ok(sym.getType())
             && plain_name()) {
    // M7 parity: the FLAT (graphs) flow gives a reg-driven struct OUTPUT port
    // the SAME `<port>_q` shadow flop + comb bridge as the bundle flow. The
    // qualification is the shared TYPE-ONLY rule, so the pyrope emission and
    // the flat lg reference name this state IDENTICALLY — the LEC's tier-1
    // name pairing then ties the two flops' free (no-reset) initial values
    // (trans_top's f8_rom_response_o_q vs the ref's f8_rom_response_o: the
    // unpaired inits diverged and refuted at step 1 on all-zero inputs).
    flat_bridge = true;
    mint_shadow();
  }

  const auto& type = sym.getType();
  if (type.getCanonicalType().isUnpackedArray() && !flat_array_syms_.contains(&sym)) {
    declare_unpacked(sym, /*is_reg=*/true);
    return;
  }
  // A packed register array is named state, not an addressable memory merely
  // because it persists across cycles -- but a runtime-indexed PACKED 2-D reg
  // `[N-1:0][W-1:0]` (W>1) IS a register file:
  // declare it as a scalar-element MEMORY `reg name:[N]uW = nil` (mirrors the
  // non-flatten scalar branch of declare_unpacked) so element reads/writes route
  // through the __memory path and LEC against an equivalent Pyrope memory. A
  // plain flat flop (the fall-through below) cannot align with a memory node.
  if (packed_mem_regs_.contains(&sym)) {
    int64_t n = 0, lo = 0;
    int w = 0;
    bool sg = false;
    if (is_packed_2d_array(type, n, w, sg, lo)) {
      Mem_info mi;
      mi.lower = lo;
      mi.descending = type.getCanonicalType().as<slang::ast::PackedArrayType>().range.isDescending();
      mi.elem_bits = w;
      mi.elem_signed = sg;
      mi.size = n;
      mi.is_tuple = false;
      mem_info_.emplace(&sym, mi);
      mem_syms_.insert(&sym);  // NOT flat_port_syms_: this routes via store/tuple_get

      auto name = lname_of(sym);
      auto& ln = *builder_.lnast;
      set_pending_loc(sym.location);
      // Verilog nonblocking memory reads see old (committed) contents, and that
      // value is DEFINED, not x: ordering="old" (fwd=0, undef=0).
      {
        auto aidx = builder_.add_child(Lnast_ntype::create_attr_set());
        ln.add_child(aidx, Lnast_node::create_ref(name));
        ln.add_child(aidx, Lnast_node::create_const("ordering"));
        ln.add_child(aidx, Lnast_node::create_const("\"old\""));
      }
      auto didx = builder_.add_child(Lnast_ntype::create_declare());
      ln.add_child(didx, Lnast_node::create_ref(name));
      auto tidx = ln.add_child(didx, Lnast_ntype::create_comp_type_array());
      emit_prim_type_int(tidx, w, sg);
      ln.add_child(tidx, Lnast_node::create_const(absl::StrCat("[", n, "]")));
      ln.add_child(didx, Lnast_node::create_const("reg"));
      // An async reset that loads a per-entry PATTERN (`spec_table <= '{33,…,0}`)
      // becomes the array's own tuple initializer. It cannot ride the scalar
      // `initial` attribute the async-reset lowering normally emits — one scalar
      // on `reg x:[N]uW` broadcasts, so the pattern would silently collapse to
      // its bottom lane. That lowering skips `initial` for these symbols.
      if (auto rit = array_reset_lanes_.find(&sym); rit != array_reset_lanes_.end()) {
        auto vidx = ln.add_child(didx, Lnast_ntype::create_tuple_add());
        for (const auto& lane : rit->second) {
          ln.add_child(vidx, Lnast_node::create_const(lane));
        }
        clear_pending_loc();
        return;
      }
      // Power-on contents from an `initial` block: `initial=` next to `= nil`,
      // power-on only (see declare_unpacked).
      ln.add_child(didx, Lnast_node::create_const("nil"));
      if (auto iit = mem_init_vals_.find(&sym); iit != mem_init_vals_.end() && !iit->second.empty()) {
        auto aidx = builder_.add_child(Lnast_ntype::create_attr_set());
        ln.add_child(aidx, Lnast_node::create_ref(name));
        ln.add_child(aidx, Lnast_node::create_const("initial"));
        ln.add_child(aidx, Lnast_node::create_const(packed_mem_contents(iit->second, mi.size, w)));
      }
      clear_pending_loc();
      return;
    }
  }
  if (!type.isIntegral() && !held_as_bits(sym)) {
    emit_unsupported(sym.location, "unsupported-var-type", std::string("variable '") + std::string(sym.name) + "' has a non-integral type");
    return;
  }

  auto ti = tinfo(type);
  // A level-sensitive latch var lowers to Ntype_op::Latch (mode "latch"); it has
  // no clock/reset — its enable (transparency condition) and din are wired by
  // tolg's finalize_regs from the body's if-merge.
  const bool latch = latch_syms_.contains(&sym) && !split_state_.contains(&sym);
  if (!latch && reg_init_vals_.contains(&sym)) {
    reg_init_applied_.insert(&sym);
  }
  set_pending_loc(sym.location);
  const auto declare_state = [&](const std::string& net, int bits, bool is_signed, bool is_latch, int64_t lsb) {
    builder_.create_declare_stmts(net, is_latch ? "latch" : "reg", int_max_str(bits, is_signed), int_min_str(bits, is_signed),
                                  "nil");  // reset/power-on attributes are emitted after the source processes are classified
    if (lsb != 0 && !is_latch) {
      const auto attr = builder_.add_child(Lnast_ntype::create_attr_set());
      builder_.lnast->add_child(attr, Lnast_node::create_ref(net));
      builder_.lnast->add_child(attr, Lnast_node::create_const("__packed_lsb"));
      builder_.lnast->add_child(attr, Lnast_node::create_const(std::to_string(lsb)));
    }
  };
  const auto name = lname_of(sym);
  if (const auto split = split_state_.find(&sym); split != split_state_.end()) {
    for (const auto& part : split->second) {
      declare_state(part.net, static_cast<int>(part.bits), false, part.latch, packed_lsb + part.lo);
    }
    // Combinational and registered bits form one order-independent value: a
    // `wire`, which a driver emitted early can read and which is legal Pyrope
    // even for an OUTPUT port. The combinational drivers write an accumulator
    // that starts with the registers' q.
    const auto max = int_max_str(ti.bits, ti.is_signed);
    const auto min = int_min_str(ti.bits, ti.is_signed);
    const auto tmp = suffixed_ref_of(name, "__composite");
    wire_split_tmp_[&sym] = tmp;
    builder_.create_declare_stmts(tmp, "mut", max, min);
    builder_.create_assign_stmts(tmp, state_value(sym));
    builder_.create_declare_stmts(name, "wire", max, min);
  } else {
    declare_state(name, ti.bits, ti.is_signed, latch, packed_lsb);
  }
  // M7 bridge: tuple output leaves driven combinationally from the shadow
  // reg's q (order-free — a reg read by name is its committed value, and so is
  // the wire of a split variable).
  if (bridge_si) {
    auto p = to_pattern(name, ti.bits, ti.is_signed);
    for (const auto& f : bridge_si->fields) {
      auto fv = extract_field(p, f.off, f.bits);
      if (f.is_signed) {
        fv = builder_.create_sext_stmts(fv, std::to_string(f.bits - 1));
      }
      emit_leaf_store(absl::StrCat(bridge_port, ".", f.name), fv);
    }
  } else if (flat_bridge) {
    // Flat-flow parity bridge: the whole port driven from the shadow's q.
    builder_.create_assign_stmts(bridge_port, name);
  }
  clear_pending_loc();
}

void Slang_context::declare_value_symbol(const slang::ast::ValueSymbol& sym, bool force_reg) {
  if (plusarg_vars_.contains(&sym)) {
    return;
  }
  if (force_reg || reg_syms_.contains(&sym)) {
    declare_reg(sym);
    return;
  }
  if (declared_.contains(&sym)) {
    return;
  }
  declared_.insert(&sym);
  emit_synth_marker(synth_attributes(body_->getCompilation().getAttributes(sym), 4), lname_of(sym));
  declare_local_drive(sym);

  const auto& type = sym.getType();
  if (type.getCanonicalType().isUnpackedArray() && !flat_array_syms_.contains(&sym)) {
    declare_unpacked(sym, /*is_reg=*/false);
    return;
  }
  // A scalar packed-struct variable lowers to per-field leaf nets (bundle),
  // never a flat packed bus — so each field is an independent LGraph net.
  if (is_scalar_struct_var(sym)) {
    declare_struct_leaves(sym);
    return;
  }
  if (!type.isIntegral() && !held_as_bits(sym)) {
    emit_unsupported(sym.location, "unsupported-var-type", std::string("variable '") + std::string(sym.name) + "' has a non-integral type");
    return;
  }

  auto ti = tinfo(type);
  auto name = lname_of(sym);

  // A net in a combinational dependency cycle is a `wire`: its single
  // continuous driver is the net's value, and reads of it are position-
  // independent (a read before the driver binds to the resolved net). No poison
  // init (that would be a competing driver) — the driver supplies the value.
  const auto undriven = undriven_init_.find(&sym);
  if (undriven == undriven_init_.end() && wire_syms_.contains(&sym) && !flat_array_syms_.contains(&sym)) {
    set_pending_loc(sym.location);
    // Declare the cyclic net at its real width/sign (a Verilog net has a known
    // type). An untyped wire gets provisional width 1, restamped from its driver
    // only at finalize_wires() — AFTER any consumer is built, so a FORWARD read
    // (the whole reason this net is a `wire`) sizes against width 1. A Hotmux/Mux
    // merging that forward-ref arm then truncates to the narrow placeholder (a
    // 64-bit forwarded value collapsed to 2 bits), miscompiling the cone. Stamping
    // the declared width up front lets every forward consumer size correctly.
    builder_.create_declare_stmts(name, "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
    clear_pending_loc();
    return;
  }

  set_pending_loc(sym.location);
  {
    // The fill takes the declared width and sign. Keep both on a partial
    // write so its untouched lanes also survive a Pyrope round trip.
    builder_.create_declare_stmts(name, "mut", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
    // An undriven variable with a constant initializer holds it (see the
    // driver census in lower_members); everything else starts as the poison.
    builder_.create_assign_stmts(name, undriven != undriven_init_.end() ? undriven->second : std::string("0b?"));
  }
  clear_pending_loc();
}

bool Slang_context::struct_is_all_scalar(const slang::ast::ValueSymbol& sym) const {
  const auto& ct = sym.getType().getCanonicalType();
  if (!ct.isStruct()) {
    return false;
  }
  for (const auto& f : ct.as<slang::ast::PackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
    if (f.getType().getCanonicalType().isStruct()) {
      return false;  // nested struct field — flat-leaf whole-read does not reassemble cleanly
    }
  }
  return true;
}

bool Slang_context::whole_copied_selfref_pattern(const slang::ast::ValueSymbol& sym) const {
  bool ok = false;
  if (const auto* drv = whole_net_driver(sym)) {
    const auto* r = drv;
    while (r->kind == slang::ast::ExpressionKind::Conversion) {
      r = &r->as<slang::ast::ConversionExpression>().operand();
    }
    size_t n_elems = 0;
    switch (r->kind) {
      case slang::ast::ExpressionKind::SimpleAssignmentPattern: n_elems = r->as<slang::ast::SimpleAssignmentPatternExpression>().elements().size(); break;
      case slang::ast::ExpressionKind::StructuredAssignmentPattern:
        n_elems = r->as<slang::ast::StructuredAssignmentPatternExpression>().elements().size();
        break;
      default: break;
    }
    if (n_elems > 0) {
      const auto& ct = sym.getType().getCanonicalType();
      size_t n_fields = 0;
      if (ct.isStruct()) {
        for ([[maybe_unused]] const auto& f : ct.as<slang::ast::PackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
          ++n_fields;
        }
      }
      if (n_elems == n_fields) {  // assign_struct_whole's pattern branch will split per leaf
        absl::flat_hash_set<const slang::ast::ValueSymbol*> visiting;
        Driver_read_cache cache;
        ok = driver_reads_target(*drv, sym, visiting, cache, 0);
      }
    }
  }
  return ok;
}

bool Slang_context::is_scalar_struct_var(const slang::ast::ValueSymbol& sym) const {
  if (interface_signals_.contains(&sym)) {
    return false;
  }
  if (auto it = scalar_struct_var_cache_.find(&sym); it != scalar_struct_var_cache_.end()) {
    return it->second;
  }
  const bool r = classify_scalar_struct_var(sym);
  scalar_struct_var_cache_.emplace(&sym, r);
  return r;
}

bool Slang_context::classify_scalar_struct_var(const slang::ast::ValueSymbol& sym) const {
  // A procedural block-local struct has one lifetime inside its branch. Keep
  // its packed value together: dotted leaf declarations/poison stores escape
  // the branch merge as dynamic tuple stores instead of scalar hardware.
  if (const auto* scope = sym.getParentScope(); scope && scope->asSymbol().kind == SymbolKind::StatementBlock) {
    return false;
  }
  // Ports are already flat (CIRCT/firtool flattens struct ports to scalars), and
  // a clocked struct keeps the existing flat-reg-bus path; only a comb/wire/mut
  // scalar packed struct becomes a per-field bundle.
  if (input_syms_.contains(&sym) || output_syms_.contains(&sym) || reg_syms_.contains(&sym) || sym.kind == SymbolKind::Parameter
      || sym.kind == SymbolKind::EnumValue || is_tracked(sym) || is_shared_net(sym)) {
    // Preserved struct parameters are packed constants, not mutable field
    // storage. Splitting them creates undriven leaves for e.g. Cfg.AxiDataWidth.
    return false;
  }
  const auto& ct = sym.getType().getCanonicalType();
  if (!(ct.isStruct() && ct.isIntegral())) {  // packed struct (unpacked structs are non-integral)
    return false;
  }
  // A struct whose whole-copy is dropped in the per-field bundle path (a field that
  // is a nested struct / array-of-struct) must stay a consistent FLAT bus — but only
  // when it is actually WHOLE-COPIED, deep-WRITTEN, or deep-accessed through an ARRAY
  // dimension (the cases the bundle path cannot route; Dispatcher's
  // `io_out_0_bits_ctrl_0 = io_in_bits_ctrl_0` became all-zero). Scoping to those
  // vars avoids flattening every such struct in a struct-heavy design.
  //
  // A plain (struct-free) packed ARRAY field — e.g. CIRCT's io-bundle
  // `logic [1:0][5:0] enq` — is fine as a leaf: its whole value is just its flat
  // bit width, same as a scalar field (field_type_is_struct_free allows it). And a
  // plain (non-array) NESTED STRUCT field is ALSO fine when the struct is only
  // deep-READ (not whole-copied / deep-written): a read `io.sub.x` routes through
  // the leaf net `io.sub` via the generic MemberAccess path, so `sub` gets its own
  // independent leaf and the false self-loop is broken (small_todo_working.md Type
  // B — a field `c` computed from a sibling `io.sub.x` in the same `'{...}` pattern
  // no longer reads the stale whole-`io` bus). Only an ARRAY-shaped non-struct-free
  // field (array-of-struct, ElementSelect on the leaf) still forces the flat bus.
  //
  // Whole-copy and deep-write keep the STRICT rule (any nested/array field ->
  // flat): a whole-copy of a nested-struct leaf and a nested-field read-modify-write
  // both need the flat whole-struct net. EXCEPTION: a whole-copied (not
  // deep-written) struct whose whole-net driver is a SELF-REFERENCING '{...}'
  // pattern (CIRCT's `_out_output` idiom — privState built from inputs,
  // mstatus/vsstatus from _out_output.privState.*) would make the flat bus a
  // FALSE combinational loop (Type C): the fields are pairwise acyclic, only
  // the whole-net granularity is cyclic. Keep it a bundle — the pattern splits
  // one element per leaf (assign_struct_whole), deep reads route through the
  // covering leaf (Type B), and the whole copy reassembles from the leaves.
  const auto use = struct_use_of(sym);
  if (use.whole_copied || use.deep_written) {
    for (const auto& f : ct.as<slang::ast::PackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
      if (!field_type_is_struct_free(f.getType())) {
        if (use.deep_written || !whole_copied_selfref_pattern(sym)) {
          return false;  // nested struct / array-of-struct field
        }
        break;  // self-ref pattern: bundle-safe, flat would be a false loop
      }
    }
  }
  if (use.deep_accessed) {
    for (const auto& f : ct.as<slang::ast::PackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
      if (field_forces_flat_bus(f.getType())) {
        // KNOWN OPEN (the DataModule__16entry / Entries* SIM comb-loop
        // cluster): extending the whole-copy branch's self-ref-pattern
        // exception here (CIRCT's register-file io idiom — `io = '{raddr,
        // rdata: <cone reading io.wdata/io.wen>, ...}` with an array-of-struct
        // wdata) fixes the standalone module but at Backend scale leaves a
        // bundle whose field store upass.tolg cannot lower ("tuple/field
        // store to 'io_enq' has no hardware lowering"). Fix order: tolg's
        // multi-element bundle store lowering first, then re-apply
        //   if (!whole_copied_selfref_pattern(sym)) return false; break;
        return false;  // array-of-struct field (a nested struct field is bundle-safe)
      }
    }
  }
  return true;
}

bool Slang_context::is_plain_scalar_net(const slang::ast::ValueSymbol& sym) const {
  const auto& ct = sym.getType().getCanonicalType();
  // isIntegral already implies hasFixedRange and rules out every unpacked array
  // (so every flat_port_syms_ entry); is_scalar_struct_var is false for a
  // non-struct. mem_syms_ still matters: a memory-ized packed 2-D reg is integral.
  return ct.isIntegral() && !ct.isStruct() && !ct.isPackedUnion() && !mem_syms_.contains(&sym) && !flat_port_syms_.contains(&sym);
}

bool Slang_context::struct_port_bundle_ok(const slang::ast::Type& t) {
  const auto& ct = t.getCanonicalType();
  if (ct.isPackedArray() && ct.isIntegral()) {
    // Keep an array port as one packed logical IO at the language boundary.
    // A downstream graph transformation may expand the port once it can
    // preserve/reaggregate the public interface provenance. Treating the array
    // itself as a struct-style field bundle here expanded every internal call
    // boundary and introduced cross-instance dependency cycles in full Minion.
    return false;
  }
  if (!ct.isStruct() || !ct.isIntegral()) {
    return false;  // packed struct only: the PORT TYPE itself (not union/enum/array-of-struct)
  }
  bool has_field = false;
  for (const auto& f : ct.as<slang::ast::PackedStructType>().membersOfType<slang::ast::FieldSymbol>()) {
    const auto& fct = f.getType().getCanonicalType();
    // A NESTED packed struct is flattened RECURSIVELY into dotted leaves
    // (`req.read_en`), so a field access lowers identically at every depth.
    // It used to disqualify the WHOLE port, which kept it a packed word — and
    // then writing field X while reading a DISJOINT field Y became a
    // self-reference on that one word, i.e. a FALSE combinational cycle in a
    // design that is acyclic field-by-field. That cost `pass.lec` three defs on
    // lhdsuite's minion (`vpu_tensorfma` plus the two parents instantiating
    // it). See lhdsuite fixme.md issue 1b and
    // lhd/tests/struct_nested_field_leaf_test.sh.
    if (fct.isStruct()) {
      if (!struct_port_bundle_ok(f.getType())) {
        return false;
      }
      has_field = true;
      continue;
    }
    if (!fct.isIntegral() || fct.getBitWidth() == 0) {
      return false;
    }
    // Every other integral field is ONE leaf, wide or narrow. That now
    // includes a multi-dim packed array, a packed array-of-struct, and a
    // packed union: each rides as a single WIDE leaf (its flat bit width) —
    // in-leaf selects stay field-relative slices and partial writes splice
    // via emit_leaf_split_rmw's per-leaf set_mask, so no new lowering is
    // needed. The point of NOT demoting the whole port over one such field:
    // a packed port is one pid, and writing field X while reading a DISJOINT
    // field Y then looks like a same-cycle self-loop — the false ring that
    // refused lhdsuite minion's id_vpu_ctrl / dcache_ctrl_resp buses. A leaf
    // with interior structure (union lanes, struct elements) keeps ONE pid;
    // if a ring threads through disjoint bits INSIDE it, the sim's bit-level
    // slice groups (graph/port_reach) take over from there.
    has_field = true;
  }
  return has_field;
}

// LEAF field list of a bundled packed-struct port. A nested packed struct is
// flattened RECURSIVELY: its children become dotted leaves (`req.read_en`) with
// ABSOLUTE bit offsets, so every depth behaves like a one-level field and the
// whole-struct reconstruct (which sums off/bits) is unchanged. Only leaves are
// emitted — an intermediate level is a name prefix, never an entry — so nothing
// double-counts. Gated by struct_port_bundle_ok, which vets the same nesting.
std::vector<Slang_context::Struct_info::Field> Slang_context::struct_port_fields(const slang::ast::Type& t) {
  std::vector<Struct_info::Field> out;
  const auto& ct = t.getCanonicalType();
  if (ct.isPackedArray()) {
    const auto* elem = ct.getArrayElementType();
    auto ti = tinfo(*elem);
    const int count = ti.bits > 0 ? static_cast<int>(ct.getBitWidth()) / ti.bits : 0;
    std::vector<Struct_info::Field> element_fields;
    if (elem->getCanonicalType().isStruct()) {
      element_fields = struct_port_fields(*elem);
    } else {
      element_fields.push_back({"", 0, ti.bits, ti.is_signed});
    }
    for (int lane = count - 1; lane >= 0; --lane) {
      for (const auto& ef : element_fields) {
        const auto name = ef.name.empty() ? absl::StrCat("e", lane) : absl::StrCat("e", lane, ".", ef.name);
        out.push_back({name, static_cast<int64_t>(lane) * ti.bits + ef.off, ef.bits, ef.is_signed});
      }
    }
    return out;
  }
  auto collect = [&out](auto&& self, const slang::ast::Type& ty, std::string_view prefix, int64_t base_off) -> void {
    const auto& st = ty.getCanonicalType().as<slang::ast::PackedStructType>();
    for (const auto& f : st.membersOfType<slang::ast::FieldSymbol>()) {
      std::string nm = prefix.empty() ? std::string(f.name) : absl::StrCat(prefix, ".", f.name);
      const auto off = base_off + static_cast<int64_t>(f.bitOffset);
      const auto& fct = f.getType().getCanonicalType();
      if (fct.isStruct() && fct.isIntegral()) {
        self(self, f.getType(), nm, off);
        continue;
      }
      auto fi = tinfo(f.getType());
      out.push_back({std::move(nm), off, fi.bits, fi.is_signed});
    }
  };
  collect(collect, t, "", 0);
  return out;
}

bool Slang_context::bundle_port_qualifies(const slang::ast::PortSymbol& port, std::string_view owner_def) const {
  if (!options_.struct_port_bundles) {
    return false;
  }
  // flat_top_io: only the TOP module's own ports go back to a packed bus, so
  // the emitted netlist is a drop-in replacement for the source module. A top
  // is never instantiated, so the instance-connection call site (which passes
  // no owner) is unaffected and def/instance stay consistent.
  if (options_.flat_top_io && !owner_def.empty() && top_defs_.count(std::string(owner_def)) != 0) {
    return false;
  }
  if (release_flat_ports_.contains(absl::StrCat(owner_def, "\x1f", port.name))) {
    return false;
  }
  if (port.direction != slang::ast::ArgumentDirection::In && port.direction != slang::ast::ArgumentDirection::Out) {
    return false;  // inout/ref excluded
  }
  // The io leaves are `<port>.<field>` dotted names — an escaped (backticked)
  // port name cannot form them; keep such a port flat. Name-based but still
  // deterministic (no body uses consulted), so def and call sites agree.
  if (port.name.empty() || std::isdigit(static_cast<unsigned char>(port.name.front())) != 0) {
    return false;
  }
  for (const char c : port.name) {
    if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_') {
      return false;
    }
  }
  return struct_port_bundle_ok(port.getType()) || vector_bundle_ports_.contains(absl::StrCat(owner_def, "\x1f", std::string(port.name)));
}

const Slang_context::Struct_info* Slang_context::bundle_port_of(const slang::ast::Symbol& sym) const {
  auto it = bundle_port_info_.find(&sym);
  return it == bundle_port_info_.end() ? nullptr : &it->second;
}

std::string Slang_context::bundle_port_body_base(const slang::ast::Symbol& sym) {
  if (auto it = bundle_out_shadow_.find(&sym); it != bundle_out_shadow_.end()) {
    return it->second;
  }
  return lname_of(sym);
}

std::string Slang_context::bundle_port_read_base(const slang::ast::Symbol& sym) {
  if (!bundle_proc_writes_.contains(&sym)) {
    if (auto it = bundle_out_resolved_.find(&sym); it != bundle_out_resolved_.end()) {
      return it->second;
    }
  }
  return bundle_port_body_base(sym);
}

std::string Slang_context::read_bundle_port_whole(const slang::ast::ValueSymbol& sym) {
  // Reconstruct the packed value from the field leaves (the inverse of the
  // whole-port write decomposition): OR each leaf, shifted to its bit offset.
  auto it = bundle_port_info_.find(&sym);
  if (it == bundle_port_info_.end()) {
    return "0";
  }
  const auto fields = it->second.fields;  // copy: builder calls can rehash the map
  auto base = bundle_port_read_base(sym);
  std::string acc;
  for (const auto& f : fields) {
    auto raw = read_leaf(absl::StrCat(base, ".", f.name));
    auto placed = to_pattern(raw, f.bits, f.is_signed);
    if (f.off != 0) {
      placed = builder_.create_shl_stmts(placed, std::to_string(f.off));
    }
    acc = acc.empty() ? placed : builder_.create_bit_or_stmts({acc, placed});
  }
  return acc.empty() ? std::string{"0"} : acc;
}

const Slang_context::Struct_info::Field* Slang_context::find_struct_field(const Struct_info& si, std::string_view name) const {
  for (const auto& f : si.fields) {
    if (f.name == name) {
      return &f;
    }
  }
  return nullptr;
}

void Slang_context::collect_struct_pattern_assigns(const slang::ast::Scope& scope) {
  using slang::ast::ExpressionKind;
  for (const auto& member : scope.members()) {
    if (member.kind == slang::ast::SymbolKind::ContinuousAssign) {
      const auto& as = member.as<slang::ast::ContinuousAssignSymbol>().getAssignment();
      if (as.kind != ExpressionKind::Assignment) {
        continue;
      }
      const auto& ae = as.as<slang::ast::AssignmentExpression>();
      const slang::ast::Expression* lhs = &ae.left();
      while (lhs->kind == ExpressionKind::Conversion) {
        lhs = &lhs->as<slang::ast::ConversionExpression>().operand();
      }
      const slang::ast::Expression* rhs = &ae.right();
      while (rhs->kind == ExpressionKind::Conversion) {
        rhs = &rhs->as<slang::ast::ConversionExpression>().operand();
      }
      const bool is_pat = rhs->kind == ExpressionKind::SimpleAssignmentPattern || rhs->kind == ExpressionKind::StructuredAssignmentPattern
                          || rhs->kind == ExpressionKind::ReplicatedAssignmentPattern;
      if (is_pat && lhs->kind == ExpressionKind::NamedValue) {
        struct_use_[&lhs->as<slang::ast::NamedValueExpression>().symbol].pattern_assigned = true;
      }
    } else if (member.kind == slang::ast::SymbolKind::GenerateBlock) {
      const auto& gen = member.as<slang::ast::GenerateBlockSymbol>();
      if (!gen.isUninstantiated) {
        collect_struct_pattern_assigns(gen);
      }
    } else if (member.kind == slang::ast::SymbolKind::GenerateBlockArray) {
      for (const auto* entry : member.as<slang::ast::GenerateBlockArraySymbol>().entries) {
        collect_struct_pattern_assigns(*entry);
      }
    }
  }
}

void Slang_context::declare_struct_leaves(const slang::ast::ValueSymbol& sym) {
  const auto& st = sym.getType().getCanonicalType().as<slang::ast::PackedStructType>();
  Struct_info si;
  si.is_wire = wire_syms_.contains(&sym);
  // A REAL tuple only when it is cyclic (wire), ALL-SCALAR — upass.detuple cannot
  // split a NESTED struct field (it defers the whole bundle), so a struct with a
  // struct-typed field keeps the flat-leaf form and its field accesses bit-slice
  // the nested leaf — AND per-field driven (a `'{...}` pattern assignment), so
  // detuple can split it. An instance-output net or a whole-expression-driven
  // struct is not pattern-assigned and stays flat.
  si.is_tuple = si.is_wire && struct_is_all_scalar(sym) && struct_use_of(sym).pattern_assigned;
  auto base = lname_of(sym);
  auto& ln = *builder_.lnast;
  set_pending_loc(sym.location);
  // A cyclic (wire) struct is emitted as a REAL tuple — `declare(io, prim_type_none,
  // wire)` + a dotted `type_spec(io.field)` per field — which upass.detuple splits
  // into per-field wire leaf nets (field reads/writes are tuple_get / field-store
  // ops). This carries the bundle/struct info through the IR (the LNAST dump and the
  // re-emitted Pyrope both show `io:(operation:u5, …)`) AND routes the slang→lg path
  // through the SAME detuple split the prp_writer's re-emitted bundle takes, so the
  // two are structurally identical for LEC. A NON-cyclic (mut) struct keeps the
  // per-field flat-leaf form (detuple leaves `mut` tuples to constprop).
  if (si.is_tuple) {
    auto d = builder_.add_child(Lnast_ntype::create_declare());
    ln.add_child(d, Lnast_node::create_ref(base));
    ln.add_child(d, Lnast_ntype::create_prim_type_none());
    ln.add_child(d, Lnast_node::create_const("wire"));
  }
  for (const auto& f : st.membersOfType<slang::ast::FieldSymbol>()) {
    auto fi = tinfo(f.getType());
    si.fields.push_back({std::string(f.name), static_cast<int64_t>(f.bitOffset), fi.bits, fi.is_signed});
    if (si.is_tuple) {
      // Dotted field type_spec (detuple reads these for the field layout).
      auto ts = builder_.add_child(Lnast_ntype::create_type_spec());
      ln.add_child(ts, Lnast_node::create_ref(absl::StrCat(base, ".", std::string(f.name))));
      emit_prim_type_int(ts, fi.bits, fi.is_signed);
    } else if (si.is_wire) {
      // A cyclic-net leaf (NOT a tuple — e.g. a nested struct): declared `wire`
      // so a forward read binds to the resolved net.
      auto leaf = absl::StrCat(base, ".", std::string(f.name));
      builder_.create_declare_stmts(leaf, "wire", int_max_str(fi.bits, fi.is_signed), int_min_str(fi.bits, fi.is_signed));
    } else {
      // A non-cyclic leaf: a `mut` net with a poison init so a read of a
      // never-assigned field is x, not a silent 0 (mirrors the scalar path).
      // SKIP the poison for a FUNCTION-scope struct (an inlined call's arg or
      // local): the arg is bound whole at the inline site, so the poison is
      // dead by construction — and when the call site sits in a unique_if
      // (case) arm, the dotted poison store survives the branch merge in a
      // field-store form tolg cannot lower (intpipe_csr_file's
      // read_fcsr_as_frm in a decode case arm).
      auto leaf = absl::StrCat(base, ".", std::string(f.name));
      builder_.create_declare_stmts(leaf, "mut", "", "");
      const auto* psc = sym.getParentScope();
      const bool fn_local = psc != nullptr && psc->asSymbol().kind == slang::ast::SymbolKind::Subroutine;
      if (!fn_local) {
        if (fi.is_signed) {
          builder_.create_assign_stmts(leaf, "0sb?");
        } else {
          std::string qmarks(static_cast<size_t>(fi.bits), '?');
          builder_.create_assign_stmts(leaf, absl::StrCat("0ub", qmarks));
        }
      }
    }
  }
  clear_pending_loc();
  struct_var_info_.emplace(&sym, std::move(si));
}

// A field WRITE of a wire-tuple struct: `store(io, 'field', value)` (the detuple
// field-store shape, rewritten to `store(io.field, value)`).
void Slang_context::emit_struct_field_set(const std::string& base, const std::string& field, const std::string& value) {
  auto& ln = *builder_.lnast;
  auto st = builder_.add_child(Lnast_ntype::create_store());
  ln.add_child(st, Lnast_node::create_ref(base));
  ln.add_child(st, Lnast_node::create_const(field));
  builder_.add_value_child_pub(st, value);
}

// A field READ of a wire-tuple struct: `tuple_get(tmp, io, 'field')` → temp (the
// detuple field-read shape, rewritten to `tmp = io.field`).
std::string Slang_context::read_struct_field_get(const std::string& base, const std::string& field) {
  auto& ln = *builder_.lnast;
  auto tg = builder_.add_child(Lnast_ntype::create_tuple_get());
  auto tmp = builder_.create_lnast_tmp();
  ln.add_child(tg, Lnast_node::create_ref(tmp));
  ln.add_child(tg, Lnast_node::create_ref(base));
  ln.add_child(tg, Lnast_node::create_const(field));
  return tmp;
}

void Slang_context::emit_leaf_store(const std::string& leaf, const std::string& value) {
  auto& ln = *builder_.lnast;
  auto st = builder_.add_child(Lnast_ntype::create_store());
  ln.add_child(st, Lnast_node::create_ref(leaf));
  builder_.add_value_child_pub(st, value);
}

std::string Slang_context::read_leaf(const std::string& leaf) {
  // Copy the leaf net into a fresh `%` temp via a raw 2-child store(tmp, ref leaf)
  // — the same read shape the SSA port-flatten emits. The temp is a plain
  // single-level name, so a consumer (op operand OR `create_assign_stmts`) never
  // re-splits the dotted leaf path.
  auto& ln = *builder_.lnast;
  auto tmp = builder_.create_lnast_tmp();
  auto st = builder_.add_child(Lnast_ntype::create_store());
  ln.add_child(st, Lnast_node::create_ref(tmp));
  ln.add_child(st, Lnast_node::create_ref(leaf));
  return tmp;
}

std::string Slang_context::read_struct_whole(const slang::ast::ValueSymbol& sym) {
  // Reconstruct the packed value from the per-field leaves (the inverse of the
  // whole-struct write decomposition): OR each leaf, shifted to its bit offset.
  if (!declared_.contains(&sym) && !input_syms_.contains(&sym)) {
    declare_value_symbol(sym, /*force_reg=*/false);
  }
  auto it = struct_var_info_.find(&sym);
  if (it == struct_var_info_.end()) {
    return "0";
  }
  auto base = lname_of(sym);
  const bool is_tuple = it->second.is_tuple;
  std::string acc;
  for (const auto& f : it->second.fields) {
    // Read each field per the struct's representation (tuple_get for a real
    // tuple, flat leaf copy otherwise), then place it at its bit offset.
    auto raw = is_tuple ? read_struct_field_get(base, f.name) : read_leaf(absl::StrCat(base, ".", f.name));
    auto placed = to_pattern(raw, f.bits, f.is_signed);
    if (f.off != 0) {
      placed = builder_.create_shl_stmts(placed, std::to_string(f.off));
    }
    acc = acc.empty() ? placed : builder_.create_bit_or_stmts({acc, placed});
  }
  return acc.empty() ? std::string{"0"} : acc;
}

namespace {

// Counts the number of STORE statements to each net (a case with one assign per
// arm is N stores; a bit-slice write chain `x#[a]=…; x#[b]=…` is N stores). A
// `wire` net that is stored more than once cannot be a single-driver wire and
// needs the mut+wire split (wire_split_tmp_).
struct Store_counter : public slang::ast::ASTVisitor<Store_counter, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_map<const slang::ast::ValueSymbol*, int>* counts = nullptr;
  absl::flat_hash_set<const slang::ast::ValueSymbol*>* partial = nullptr;  // any bit-slice/field/element store
  // The stores that the body of a called function makes outside it.
  std::function<void(const slang::ast::SubroutineSymbol&, Store_counter&)> called;

  void handle(const slang::ast::CallExpression& expr) {
    if (called && !expr.isSystemCall()) {
      called(*std::get<0>(expr.subroutine), *this);
    }
    visitDefault(expr);
  }

  void note(const slang::ast::Expression& l) {
    const slang::ast::Expression* e = &l;
    while (e->kind == ExpressionKind::Conversion) {
      e = &e->as<slang::ast::ConversionExpression>().operand();
    }
    // A WHOLE store is a bare NamedValue/HierarchicalValue LHS; anything else
    // (RangeSelect/ElementSelect/MemberAccess) is a partial (set_mask) write —
    // it cannot be a single whole-driver wire on its own.
    const bool whole = e->kind == ExpressionKind::NamedValue || e->kind == ExpressionKind::HierarchicalValue;
    if (const auto* s = lhs_base_symbol(*e)) {
      ++(*counts)[s];
      if (!whole && partial != nullptr) {
        partial->insert(s);
      }
    }
  }

  void handle(const slang::ast::UnaryExpression& expr) {
    using slang::ast::UnaryOperator;
    if (expr.op == UnaryOperator::Preincrement || expr.op == UnaryOperator::Postincrement || expr.op == UnaryOperator::Predecrement
        || expr.op == UnaryOperator::Postdecrement) {
      note(expr.operand());
    }
    visitDefault(expr);
  }

  void handle(const slang::ast::AssignmentExpression& expr) {
    const auto& lhs = expr.left();
    if (lhs.kind == ExpressionKind::Concatenation) {
      for (const auto* op : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
        note(*op);
      }
    } else if (lhs.kind == ExpressionKind::SimpleAssignmentPattern) {
      for (const auto* op : lhs.as<slang::ast::SimpleAssignmentPatternExpression>().elements()) {
        note(slang_release::output_target(*op));
      }
    } else {
      note(lhs);
    }
    visitDefault(expr);
  }
};

// Per-driver def/use collection for the dependency sort. Reads are every
// NamedValue in rvalue position plus partial-write LHS bases (the RMW
// lowering reads them); full scalar-write LHS bases are NOT reads.
struct Dep_collector : public slang::ast::ASTVisitor<Dep_collector, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_set<const slang::ast::ValueSymbol*> reads;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> writes;
  // GENUINE reads only — a value an expression actually reads (an rvalue, or a
  // selector index). note_lhs's base insert is NOT one of these: a partial
  // write records a base read purely because the ORDERED lowering spells
  // `x[0] = e` as `mut x__w1 = x; x__w1#[0] = e`. Telling the two apart is what
  // lets the driver-order check below see a driver that really does read bits
  // its SIBLINGS write.
  absl::flat_hash_set<const slang::ast::ValueSymbol*> rhs_reads;
  // What the body of a called function reads from outside it.
  std::function<void(const slang::ast::SubroutineSymbol&, Dep_collector&)> called;

  void handle(const slang::ast::CallExpression& expr) {
    if (called && !expr.isSystemCall()) {
      called(*std::get<0>(expr.subroutine), *this);
    }
    visitDefault(expr);
  }

  // Every SELECTOR nested along an lvalue PATH is a genuine rvalue read of its
  // index (`q[i][j].f = e` reads both `i` and `j`), while the path's own base is
  // a write target, not an rvalue. Descending with visit() would record the base
  // as an rhs_read; this walks the path and visits only the selectors. Missing
  // them is exactly the failure the MemberAccess rvalue handler below documents,
  // in its lvalue mirror: the index net ends up with no reader at all.
  void note_path_selectors(const slang::ast::Expression& e) {
    switch (e.kind) {
      case ExpressionKind::Conversion   : note_path_selectors(e.as<slang::ast::ConversionExpression>().operand()); return;
      case ExpressionKind::MemberAccess : note_path_selectors(e.as<slang::ast::MemberAccessExpression>().value()); return;
      case ExpressionKind::ElementSelect: {
        const auto& es = e.as<slang::ast::ElementSelectExpression>();
        es.selector().visit(*this);
        note_path_selectors(es.value());
        return;
      }
      case ExpressionKind::RangeSelect: {
        const auto& rs = e.as<slang::ast::RangeSelectExpression>();
        rs.left().visit(*this);
        rs.right().visit(*this);
        note_path_selectors(rs.value());
        return;
      }
      default: return;
    }
  }

  void note_lhs(const slang::ast::Expression& lhs) {
    switch (lhs.kind) {
      case ExpressionKind::NamedValue       :
      case ExpressionKind::HierarchicalValue: writes.insert(&interface_signal(lhs.as<slang::ast::ValueExpressionBase>().symbol)); return;
      case ExpressionKind::Conversion       : note_lhs(lhs.as<slang::ast::ConversionExpression>().operand()); return;
      case ExpressionKind::Concatenation:
        for (const auto* op : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
          note_lhs(*op);
        }
        return;
      case ExpressionKind::SimpleAssignmentPattern:
        for (const auto* op : lhs.as<slang::ast::SimpleAssignmentPatternExpression>().elements()) {
          note_lhs(slang_release::output_target(*op));
        }
        return;
      case ExpressionKind::ElementSelect: {
        const auto& es = lhs.as<slang::ast::ElementSelectExpression>();
        es.selector().visit(*this);
        note_path_selectors(es.value());  // `q[i][j] = e` also reads `i`
        if (const auto* sym = lhs_base_symbol(es.value())) {
          writes.insert(sym);
          reads.insert(sym);  // partial write reads the base (RMW)
        }
        return;
      }
      case ExpressionKind::RangeSelect: {
        const auto& rs = lhs.as<slang::ast::RangeSelectExpression>();
        rs.left().visit(*this);
        rs.right().visit(*this);
        note_path_selectors(rs.value());
        if (const auto* sym = lhs_base_symbol(rs.value())) {
          writes.insert(sym);
          reads.insert(sym);
        }
        return;
      }
      case ExpressionKind::MemberAccess: {
        note_path_selectors(lhs.as<slang::ast::MemberAccessExpression>().value());  // `q[i].f = e` reads `i`
        if (const auto* sym = lhs_base_symbol(lhs)) {
          writes.insert(sym);
          reads.insert(sym);
        }
        return;
      }
      default:
        if (const auto* sym = lhs_base_symbol(lhs)) {
          writes.insert(sym);
          reads.insert(sym);
        }
    }
  }

  void handle(const slang::ast::UnaryExpression& expr) {
    using slang::ast::UnaryOperator;
    if (expr.op == UnaryOperator::Preincrement || expr.op == UnaryOperator::Postincrement || expr.op == UnaryOperator::Predecrement
        || expr.op == UnaryOperator::Postdecrement) {
      note_lhs(expr.operand());
    }
    visitDefault(expr);
  }

  void handle(const slang::ast::AssignmentExpression& expr) {
    note_lhs(expr.left());
    expr.right().visit(*this);
    if (expr.timingControl != nullptr) {
      expr.timingControl->visit(*this);
    }
  }

  void handle(const slang::ast::VariableDeclStatement& stmt) {
    // Automatic locals inside a process are not separate module drivers, but
    // their initializer cones still belong to THIS process driver. Slang's
    // generic statement visitor does not descend through the declaration's
    // VariableSymbol initializer. Without doing so, a FIRRTL-style
    // `automatic t tmp = child_out.field; q <= tmp;` records only a read of
    // `tmp`; the producer instance is absent from the dependency graph and the
    // process may snapshot the aggregate before its driver is emitted.
    if (const auto* init = stmt.symbol.getInitializer()) {
      init->visit(*this);
    }
  }

  void handle(const slang::ast::MemberAccessExpression& expr) {
    // A member expression's ValueExpressionBase::symbol is the FIELD symbol,
    // while an instance output connection is recorded against the ROOT net.
    // Using the field here therefore loses the writer->reader dependency for
    // `child_out.bundle.field`: a sequential consumer can emit before the
    // child instance, snapshot the aggregate's poison initializer, and fold
    // the real child-output arm away on the Pyrope round trip.  Dependency
    // ordering is per storage object, so canonicalize member reads to the same
    // root symbol note_lhs() uses for writes.
    if (const auto* sym = lhs_base_symbol(expr)) {
      reads.insert(sym);
      rhs_reads.insert(sym);
    }
    // KEEP DESCENDING. Defining handle() REPLACES slang's default traversal for
    // this node, so returning here discards the whole sub-expression — and with
    // it every read nested in a SELECTOR. `data_i[lfsr_bin].tag` then recorded
    // only `data_i`, and `lfsr_bin` had no reader at all: the back-edge wire
    // classification never saw the early read, the net stayed a `0sb?`-poisoned
    // `mut`, its instance-output binding (`lfsr_bin = i_lfsr.refill_way_bin`)
    // emitted after every reader and was dropped as dead, and CVA6's
    // miss_handler read an X way-index forever (`data_i[lfsr_bin]`, 3 sites).
    expr.value().visit(*this);
  }

  void handle(const slang::ast::ValueExpressionBase& expr) {
    reads.insert(&interface_signal(expr.symbol));
    rhs_reads.insert(&interface_signal(expr.symbol));
  }
};

}  // namespace

bool Slang_context::port_direction_supported(const slang::ast::PortSymbol& port) const {
  if (port.direction == slang::ast::ArgumentDirection::InOut) {
    return options_.inout_as_driven || is_pair_port(port);
  }
  return port.direction != slang::ast::ArgumentDirection::Ref;
}

bool Slang_context::port_is_output(const slang::ast::PortSymbol& port) {
  if (is_pair_port(port)) {
    return true;
  }
  if (port.direction == slang::ast::ArgumentDirection::InOut && options_.inout_as_driven) {
    return inout_port_driven(port);
  }
  return port.direction == slang::ast::ArgumentDirection::Out;
}

// Does the module body that owns `port` drive its internal net? Continuous
// assigns, procedural writes and the output side of child instances count, with
// the same write notion (Dep_collector) the driver ordering uses; a child's own
// inout is an output exactly when that child drives it.
bool Slang_context::inout_port_driven(const slang::ast::PortSymbol& port) {
  if (const auto it = inout_driven_.find(&port); it != inout_driven_.end()) {
    return it->second;
  }
  bool driven = false;
  const auto* net = port.internalSymbol;
  if (net != nullptr && slang::ast::ValueSymbol::isKind(net->kind)) {
    const auto* sym = &net->as<slang::ast::ValueSymbol>();
    Dep_collector dc;
    std::function<void(const slang::ast::Scope&)> walk = [&](const slang::ast::Scope& scope) {
      for (const auto& member : scope.members()) {
        if (dc.writes.contains(sym)) {
          return;
        }
        switch (member.kind) {
          case SymbolKind::ContinuousAssign: member.as<slang::ast::ContinuousAssignSymbol>().getAssignment().visit(dc); break;
          case SymbolKind::ProceduralBlock : member.as<slang::ast::ProceduralBlockSymbol>().getBody().visit(dc); break;
          case SymbolKind::Instance:
            for (const auto* conn : member.as<slang::ast::InstanceSymbol>().getPortConnections()) {
              const auto* expr = conn->getExpression();
              if (expr == nullptr || conn->port.kind != SymbolKind::Port || !port_is_output(conn->port.as<slang::ast::PortSymbol>())) {
                continue;
              }
              expr = &slang_release::output_target(*expr);
              dc.note_lhs(*expr);
            }
            break;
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
          case SymbolKind::InstanceArray: walk(member.as<slang::ast::InstanceArraySymbol>()); break;
          default                       : break;
        }
      }
    };
    walk(*port.getParentScope());
    driven = dc.writes.contains(sym);
  }
  inout_driven_.emplace(&port, driven);
  return driven;
}

// What everything but the `initial` blocks writes of this symbol of the module
// being lowered; null when nothing drives it. Asked before the declares, so
// before lower_members takes its own census; a connection whose direction is
// unknown counts as a driver.
const Slang_context::Entry_writes* Slang_context::module_writes(const slang::ast::ValueSymbol& sym) {
  if (!body_drives_) {
    // Records a write to one constant entry; any other target counts as a
    // write to every entry.
    struct Entry_scan : public slang::ast::ASTVisitor<Entry_scan, slang::ast::VisitFlags::AllGood> {
      Slang_context* self = nullptr;
      absl::flat_hash_map<const slang::ast::ValueSymbol*, Entry_writes>* out = nullptr;
      void target(const slang::ast::Expression& e) {
        if (e.kind == ExpressionKind::Conversion) {
          target(e.as<slang::ast::ConversionExpression>().operand());
          return;
        }
        if (e.kind == ExpressionKind::Concatenation) {
          for (const auto* op : e.as<slang::ast::ConcatenationExpression>().operands()) {
            target(*op);
          }
          return;
        }
        const auto* base = lhs_base_symbol(e);
        if (base == nullptr) {
          return;  // module_writes counts it as a write to every entry
        }
        const slang::ast::Expression* selector = nullptr;  // the one next to the variable
        for (const auto* at = &e; at->kind != ExpressionKind::NamedValue && at->kind != ExpressionKind::HierarchicalValue;) {
          selector = nullptr;
          if (at->kind == ExpressionKind::ElementSelect) {
            selector = &at->as<slang::ast::ElementSelectExpression>().selector();
            at = &at->as<slang::ast::ElementSelectExpression>().value();
          } else if (at->kind == ExpressionKind::MemberAccess) {
            at = &at->as<slang::ast::MemberAccessExpression>().value();
          } else if (at->kind == ExpressionKind::RangeSelect) {
            at = &at->as<slang::ast::RangeSelectExpression>().value();
          } else {
            break;
          }
        }
        auto& writes = (*out)[base];
        if (const auto index = selector == nullptr ? std::nullopt : self->try_eval_int(*selector)) {
          writes.entries.insert(*index);
        } else {
          writes.every = true;
        }
      }
      void handle(const slang::ast::AssignmentExpression& a) {
        target(a.left());
        visitDefault(a);
      }
      void handle(const slang::ast::UnaryExpression& u) {
        if (slang::ast::OpInfo::isLValue(u.op)) {
          target(u.operand());
        }
        visitDefault(u);
      }
    } scan;
    absl::flat_hash_map<const slang::ast::ValueSymbol*, Entry_writes> writes;
    scan.self = this;
    scan.out = &writes;
    Dep_collector dc;
    auto note_any = [&](const slang::ast::Expression* expr) {
      if (expr != nullptr) {
        expr->visit(dc);
        expr->visit(scan);
        dc.note_lhs(*expr);
        dc.writes.insert(dc.reads.begin(), dc.reads.end());
        if (expr->kind != ExpressionKind::Assignment) {
          for (const auto* named : dc.reads) {
            writes[named].every = true;
          }
        }
      }
    };
    std::function<void(const slang::ast::Scope&)> walk = [&](const slang::ast::Scope& scope) {
      for (const auto& member : scope.members()) {
        if (visit_generate_scope(member, walk)) {
          continue;
        }
        switch (member.kind) {
          case SymbolKind::ContinuousAssign:
            member.as<slang::ast::ContinuousAssignSymbol>().getAssignment().visit(dc);
            member.as<slang::ast::ContinuousAssignSymbol>().getAssignment().visit(scan);
            break;
          case SymbolKind::ProceduralBlock:
            if (const auto& block = member.as<slang::ast::ProceduralBlockSymbol>(); block.procedureKind != slang::ast::ProceduralBlockKind::Initial) {
              block.getBody().visit(dc);
              block.getBody().visit(scan);
            }
            break;
          case SymbolKind::InstanceArray: walk(member.as<slang::ast::InstanceArraySymbol>()); break;
          case SymbolKind::Instance:
            for (const auto* conn : member.as<slang::ast::InstanceSymbol>().getPortConnections()) {
              if (conn->port.kind != SymbolKind::Port || port_is_output(conn->port.as<slang::ast::PortSymbol>())) {
                note_any(conn->getExpression());
              }
            }
            break;
          case SymbolKind::PrimitiveInstance:
            for (const auto* conn : member.as<slang::ast::PrimitiveInstanceSymbol>().getPortConnections()) {
              note_any(conn);
            }
            break;
          case SymbolKind::UninstantiatedDef:
            for (const auto* conn : member.as<slang::ast::UninstantiatedDefSymbol>().getPortConnections()) {
              note_any(unknown_conn_expr(conn));
            }
            break;
          default: break;
        }
      }
    };
    walk(*body_);
    for (const auto* written : dc.writes) {
      if (auto [it, unseen] = writes.try_emplace(written); unseen) {
        it->second.every = true;
      }
    }
    body_drives_ = std::move(writes);
  }
  const auto it = body_drives_->find(&sym);
  return it == body_drives_->end() ? nullptr : &it->second;
}

// External nets connected to an instance's PURELY-STATE output ports — an
// output whose internal driver is a submodule flop/latch q (so it is
// combinationally independent of every input at the module boundary, exactly
// like a state q at this level). A read of such a net is order-free: it must
// NOT make the reader depend on the instance. Otherwise a pipeline-register
// feedback — a forward path reads
// `stage_reg.out`, whose `stage_reg.in = f(forwarded)` — is mistaken for a comb
// loop, and the cyclic-net `wire` fallback then routes the (now position-
// independent) read through the wrong driver (the forwarding mux), miscompiling
// every consumer of that stage register's output (e.g. io_dmem_address reading a
// don't-care instead of the ex/mem result).
static void collect_state_outputs(const slang::ast::InstanceSymbol& inst, absl::flat_hash_set<const slang::ast::Symbol*>& ext_nets) {
  // The INSTANCE's own body (NOT getCanonicalBody) so the reg set computed below
  // and this instance's port.internalSymbol reference the same per-instance
  // symbols. With the canonical (first-instance) body, every non-first instance
  // — e.g. pipeB_* mirroring pipeA_* — would find no port match and keep its
  // false comb-loop back-edges.
  const auto* body = &inst.body;

  // (1) Submodule state set: vars written nonblocking in an edge-sensitive
  // always or an always_latch. A latch q is just as much a state cut here as a
  // flop q; omitting it made legal instance-output feedback bind the parent's
  // poison initializer instead (minion intpipe_mul_div_ctl/mdctl_dw_2q).
  absl::flat_hash_set<const slang::ast::Symbol*> regs;
  for (const auto& member : body->members()) {
    if (member.kind != SymbolKind::ProceduralBlock) {
      continue;
    }
    const auto& pbs = member.as<slang::ast::ProceduralBlockSymbol>();
    const bool is_state_proc = pbs.procedureKind == slang::ast::ProceduralBlockKind::AlwaysLatch || edge_trigger_count(pbs) > 0;
    if (!is_state_proc) {
      continue;
    }
    Write_collector wc;
    pbs.getBody().visit(wc);
    for (const auto* s : wc.nonblocking) {
      regs.insert(s);
    }
  }

  // (2) internal output nets that are a pure reg q: the net IS a reg, or is
  //     driven by exactly `assign net = reg_q` (a bare reference, modulo casts).
  absl::flat_hash_set<const slang::ast::Symbol*> reg_driven;
  for (const auto& member : body->members()) {
    if (member.kind != SymbolKind::ContinuousAssign) {
      continue;
    }
    const auto& as = member.as<slang::ast::ContinuousAssignSymbol>().getAssignment();
    if (as.kind != ExpressionKind::Assignment) {
      continue;
    }
    const auto& ae = as.as<slang::ast::AssignmentExpression>();
    const auto* lhs = lhs_base_symbol(ae.left());
    if (lhs == nullptr) {
      continue;
    }
    const slang::ast::Expression* rhs = &ae.right();
    while (rhs->kind == ExpressionKind::Conversion) {
      rhs = &rhs->as<slang::ast::ConversionExpression>().operand();
    }
    if (rhs->kind == ExpressionKind::NamedValue && regs.contains(&interface_signal(rhs->as<slang::ast::ValueExpressionBase>().symbol))) {
      reg_driven.insert(lhs);
    }
  }

  // (3) mark the external net of every output port whose internal symbol is a
  //     pure reg q. Conservative: any output we cannot prove registered keeps
  //     its combinational dependency (the prior behavior), so this never breaks
  //     a real comb path — it only removes false back-edges.
  for (const auto* conn : inst.getPortConnections()) {
    const auto* expr = conn->getExpression();
    if (expr == nullptr || conn->port.kind != SymbolKind::Port) {
      continue;
    }
    const auto& port = conn->port.as<slang::ast::PortSymbol>();
    if (port.direction != slang::ast::ArgumentDirection::Out || port.internalSymbol == nullptr) {
      continue;
    }
    if (!regs.contains(port.internalSymbol) && !reg_driven.contains(port.internalSymbol)) {
      continue;
    }
    const auto* target = expr;
    target = &slang_release::output_target(*target);
    if (const auto* sym = lhs_base_symbol(*target)) {
      ext_nets.insert(sym);
    }
  }
}

// Constant first-dimension selects identify disjoint portions of the same
// packed/unpacked array. Keep whole or dynamic reads conservative.
struct Element_reads : public slang::ast::ASTVisitor<Element_reads, slang::ast::VisitFlags::AllGood> {
  std::function<std::optional<int64_t>(const slang::ast::Expression&)> eval;
  absl::flat_hash_map<const slang::ast::ValueSymbol*, absl::flat_hash_set<int64_t>> elements;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> whole;

  void handle(const slang::ast::NamedValueExpression& e) { whole.insert(&e.symbol); }
  void handle(const slang::ast::HierarchicalValueExpression& e) { whole.insert(&e.symbol); }
  void handle(const slang::ast::ElementSelectExpression& e) {
    const auto& base = e.value();
    if (base.kind == ExpressionKind::NamedValue || base.kind == ExpressionKind::HierarchicalValue) {
      if (auto index = eval(e.selector())) {
        elements[&interface_signal(base.as<slang::ast::ValueExpressionBase>().symbol)].insert(*index);
        e.selector().visit(*this);
        return;
      }
    }
    visitDefault(e);
  }
};

void Slang_context::lower_members(const slang::ast::Scope& scope) {
  // ── pass 1: collect drivers (recursing through generate blocks) ───────────
  struct Driver {
    const slang::ast::Symbol* member = nullptr;
    std::string prefix{};  // genblk name prefix at collection point
    absl::flat_hash_set<const slang::ast::ValueSymbol*> reads{};
    absl::flat_hash_set<const slang::ast::ValueSymbol*> writes{};
    // Subset of `writes`: an instance drives them by way of a modport, all their bits at once.
    absl::flat_hash_set<const slang::ast::ValueSymbol*> modport_writes{};
    // UninstantiatedDef (blackbox) only: inferred per-connection direction,
    // aligned with getPortConnections() (see the inference pass below).
    std::vector<bool> bb_outs{};
    // Subset of `reads` that is a GENUINE read (see Dep_collector::rhs_reads).
    // Left empty for driver kinds that do not collect it, which keeps them out
    // of the driver-order check below.
    absl::flat_hash_set<const slang::ast::ValueSymbol*> rhs_reads{};
    // True when this driver was elaborated from a generate loop. Multiple
    // partial continuous assignments only have the unsupported cross-iteration
    // ordering ambiguity in that context; ordinary source-level split drivers
    // retain their source order.
    bool in_generate_loop = false;
  };
  // Every set/vector default-constructs empty, so a construction site names only
  // `member` and `prefix` -- adding a field must not mean editing five brace
  // lists again (this struct grew one and all five had to change).
  std::vector<Driver> drivers;
  std::vector<size_t> unknown_idx;  // drivers[] entries that are blackbox instances
  // External nets driven by pure flop/latch state outputs; reads of them are
  // order-free (see collect_state_outputs) so pass 2 skips their back-edges.
  absl::flat_hash_set<const slang::ast::Symbol*> seq_out_nets;
  // Ordinary (non-generated) partial continuous drivers that read sibling
  // slices of the same net. Their RHS must read the resolved wire while their
  // LHS writes the split accumulator; see emit_driver below.
  absl::flat_hash_set<const slang::ast::ValueSymbol*> resolved_cont_selfrefs;
  size_t generate_loop_depth = 0;
  // Variables whose declaration initializer is not a register's power-on value, with it.
  std::vector<std::pair<const slang::ast::ValueSymbol*, const slang::ast::Expression*>> initialized_vars;

  const auto collector = [this]() {
    Dep_collector dc;
    dc.called = [this](const slang::ast::SubroutineSymbol& sub, Dep_collector& caller) {
      for (const auto& [sym, bits] : drive_map(sub)) {
        if (!bits.reads.empty() || !bits.scans.empty()) {
          caller.reads.insert(sym);
          caller.rhs_reads.insert(sym);
        }
      }
    };
    return dc;
  };
  std::function<void(const slang::ast::Scope&)> collect = [&](const slang::ast::Scope& sc) {
    for (const auto& member : sc.members()) {
      if (const auto [vs, init] = declaration_initializer(member);
          init != nullptr && !reg_init_vals_.contains(vs) && !array_decl_inits_.contains(vs) && !plusarg_vars_.contains(vs)) {
        // Decided after the driver census below: with no driver at all the
        // initializer IS the variable's value (undriven_init).
        initialized_vars.emplace_back(vs, init);
      }
      switch (member.kind) {
        case SymbolKind::Port             :
        case SymbolKind::Variable:  // no driver of its own
        case SymbolKind::InterfacePort    :
        case SymbolKind::DefParam         :  // Already applied by slang during instance elaboration.
        case SymbolKind::Parameter        :
        case SymbolKind::TypeParameter    :
        case SymbolKind::TypeAlias        :
        case SymbolKind::TransparentMember:
        case SymbolKind::EmptyMember      :
        case SymbolKind::Genvar           :
        case SymbolKind::StatementBlock   :  // lowered where referenced (slang puts them next to procedures)
        case SymbolKind::Subroutine       :  // bodies fold at call sites or are diagnosed there
        case SymbolKind::ElabSystemTask   :  // $info/$warning/$error handled by slang itself
        case SymbolKind::WildcardImport   :  // `import pkg::*` — slang already resolved the names
        case SymbolKind::ExplicitImport   :  // `import pkg::sym` — ditto
        case SymbolKind::Modport          :  // interface modport view; not codegen-relevant here
        case SymbolKind::AssertionPort    :  // property/sequence formal args
        case SymbolKind::Sequence         :  // named sequences (assertion-only, not synthesized)
        case SymbolKind::Property         :  // named properties (assertion-only, not synthesized)
          break;

        case SymbolKind::Net: {
          const auto& ns = member.as<slang::ast::NetSymbol>();
          if (const auto* expr = ns.getInitializer()) {
            Driver d{.member = &member, .prefix = genblk_prefix_};
            auto dc = collector();
            expr->visit(dc);
            d.reads = std::move(dc.reads);
            d.writes.insert(&ns);
            drivers.push_back(std::move(d));
          }
          break;
        }

        case SymbolKind::ContinuousAssign: {
          Driver d{.member = &member, .prefix = genblk_prefix_};
          auto dc = collector();
          member.as<slang::ast::ContinuousAssignSymbol>().getAssignment().visit(dc);
          d.reads = std::move(dc.reads);
          d.writes = std::move(dc.writes);
          d.rhs_reads = std::move(dc.rhs_reads);
          d.in_generate_loop = generate_loop_depth != 0;
          drivers.push_back(std::move(d));
          break;
        }

        case SymbolKind::ProceduralBlock: {
          Driver d{.member = &member, .prefix = genblk_prefix_};
          auto dc = collector();
          member.as<slang::ast::ProceduralBlockSymbol>().getBody().visit(dc);
          d.reads = std::move(dc.reads);
          d.writes = std::move(dc.writes);
          d.rhs_reads = std::move(dc.rhs_reads);
          drivers.push_back(std::move(d));
          break;
        }

        case SymbolKind::PrimitiveInstance: {
          const auto& primitive = member.as<slang::ast::PrimitiveInstanceSymbol>();
          const auto name = primitive.primitiveType.name;
          const auto outputs = slang_release::gate_outputs(primitive);
          if (!outputs) {
            emit_unsupported(member.location, "unsupported-primitive", std::string("primitive '") + std::string(name) + "' is not supported by --reader slang");
            break;
          }
          Driver d{.member = &member, .prefix = genblk_prefix_};
          const auto ports = primitive.getPortConnections();
          for (size_t i = 0; i < ports.size(); ++i) {
            auto dc = collector();
            if (i < *outputs) {
              const auto* target = ports[i];
              target = &slang_release::output_target(*target);
              dc.note_lhs(*target);
            } else {
              ports[i]->visit(dc);
            }
            d.reads.insert(dc.reads.begin(), dc.reads.end());
            d.writes.insert(dc.writes.begin(), dc.writes.end());
          }
          drivers.push_back(std::move(d));
          break;
        }

        case SymbolKind::Instance: {
          if (member.as<slang::ast::InstanceSymbol>().isInterface()) {
            break;  // passive interface storage was prepared before driver collection
          }
          collect_state_outputs(member.as<slang::ast::InstanceSymbol>(), seq_out_nets);
          Driver d{.member = &member, .prefix = genblk_prefix_};
          for (const auto* conn : member.as<slang::ast::InstanceSymbol>().getPortConnections()) {
            if (conn->port.kind == SymbolKind::InterfacePort) {
              for (const auto& leaf : interface_port_leaves(conn->port.as<slang::ast::InterfacePortSymbol>(), conn->getIfaceConn())) {
                (leaf.output ? d.writes : d.reads).insert(leaf.signal);
                if (leaf.output) {
                  d.modport_writes.insert(leaf.signal);
                }
              }
              continue;
            }
            const auto* expr = conn->getExpression();
            if (expr == nullptr || conn->port.kind != SymbolKind::Port) {
              continue;
            }
            auto dc = collector();
            if (port_is_output(conn->port.as<slang::ast::PortSymbol>())) {
              const auto* target = expr;
              target = &slang_release::output_target(*target);
              dc.note_lhs(*target);
            } else {
              expr->visit(dc);
            }
            d.reads.insert(dc.reads.begin(), dc.reads.end());
            d.writes.insert(dc.writes.begin(), dc.writes.end());
          }
          drivers.push_back(std::move(d));
          break;
        }

        case SymbolKind::GenerateBlock: {
          const auto& gen = member.as<slang::ast::GenerateBlockSymbol>();
          if (gen.isUninstantiated) {
            break;
          }
          auto saved_prefix = genblk_prefix_;
          if (!gen.name.empty() || gen.getParentScope()->asSymbol().kind != SymbolKind::GenerateBlockArray) {
            genblk_prefix_ = absl::StrCat(genblk_prefix_, gen.getExternalName(), "_");
          }
          collect(gen);
          genblk_prefix_ = saved_prefix;
          break;
        }

        case SymbolKind::GenerateBlockArray: {
          const auto& arr = member.as<slang::ast::GenerateBlockArraySymbol>();
          auto saved_prefix = genblk_prefix_;
          ++generate_loop_depth;
          for (const auto* entry : arr.entries) {
            std::string idx_txt = entry->arrayIndex != nullptr ? entry->arrayIndex->toString() : std::to_string(entry->constructIndex);
            genblk_prefix_ = absl::StrCat(saved_prefix, arr.getExternalName(), "_", idx_txt, "_");
            collect(*entry);
          }
          --generate_loop_depth;
          genblk_prefix_ = saved_prefix;
          break;
        }

        case SymbolKind::InstanceArray: {
          // An ARRAYED instantiation (`foo u_leaf[3:0](.a(x), …)`, which is
          // also what `br_misc_unused #(…) br_misc_unused_``name`` (…)` becomes
          // when bedrock's `BR_UNUSED(sig[hi:0])` macro pastes a part-select
          // into the instance NAME). slang has already expanded it into one
          // nameless InstanceSymbol per element inside this array scope, each
          // carrying its OWN port connections with the per-element slicing
          // (or the whole-signal broadcast) already resolved -- so every
          // element lowers exactly like a standalone instance and the only
          // thing left to do is walk into the scope. Nested arrays
          // (`u[1:0][3:0]`) nest InstanceArray scopes and recurse here again.
          collect(member.as<slang::ast::InstanceArraySymbol>());
          break;
        }

        case SymbolKind::UninstantiatedDef: {
          // Unknown-module instance. Under a USER --ignore-unknown-modules it
          // is kept as an opaque blackbox sub-instance (slang has no port
          // directions for it, so reads/writes are filled by the inference
          // pass below); otherwise a typo'd module name stays a clean error.
          const auto& ud = member.as<slang::ast::UninstantiatedDefSymbol>();
          if (!options_.blackbox_unknown || ud.isChecker()) {
            emit_unsupported(member.location, "unknown-module",
                             std::string("instance '") + std::string(member.name) + "' refers to an unknown module (no definition in this compile)",
                             "provide the module source, or pass `-- --ignore-unknown-modules` to keep it as a blackbox "
                             "instance (pyrope emission imports it)");
            break;
          }
          drivers.push_back(Driver{.member = &member, .prefix = genblk_prefix_});
          unknown_idx.push_back(drivers.size() - 1);
          break;
        }

        default:
          emit_unsupported(member.location, "unsupported-member",
                           std::string("module member '") + std::string(member.name) + "' (kind " + std::string(slang::ast::toString(member.kind))
                               + ") is not supported by --reader slang");
      }
    }
  };
  collect(scope);

  // ── pass 1b: blackbox port-direction inference ─────────────────────────────
  // An unknown module gives slang no port directions, so infer them from how
  // the module uses the connected net:
  //   input  (confident) — a computed rvalue, a module input, or a net WRITTEN
  //                        by known logic (assign/process/net-init/known
  //                        instance output);
  //   output (confident) — an undriven lvalue net that known logic READS or
  //                        that goes to a module output;
  //   ambiguous          — neither written nor read by anything known, incl. a
  //                        net between two blackboxes: the direction cannot be
  //                        guessed, so warn and assume (first blackbox in
  //                        source order drives it, later ones read it).
  if (!unknown_idx.empty()) {
    absl::flat_hash_set<const slang::ast::ValueSymbol*> driven;         // written by known logic
    absl::flat_hash_set<const slang::ast::ValueSymbol*> read_by_known;  // read by known logic
    for (const auto& d : drivers) {                                     // blackbox drivers are still empty here
      driven.insert(d.writes.begin(), d.writes.end());
      read_by_known.insert(d.reads.begin(), d.reads.end());
    }
    // Nets an earlier blackbox claimed as its output (the ambiguous-guess
    // trail), mapped to that blackbox for the warning text.
    absl::flat_hash_map<const slang::ast::ValueSymbol*, const slang::ast::UninstantiatedDefSymbol*> bb_claimed;

    // All lvalue root symbols of a connection expr, or false for a shape that
    // cannot be written (a computed rvalue — definitely an input).
    std::function<bool(const slang::ast::Expression&, std::vector<const slang::ast::ValueSymbol*>&)> lvalue_roots
        = [&](const slang::ast::Expression& e, std::vector<const slang::ast::ValueSymbol*>& roots) -> bool {
      if (e.kind == ExpressionKind::Concatenation) {
        for (const auto* op : e.as<slang::ast::ConcatenationExpression>().operands()) {
          if (!lvalue_roots(*op, roots)) {
            return false;
          }
        }
        return true;
      }
      const auto* sym = lhs_base_symbol(e);
      if (sym == nullptr) {
        return false;
      }
      roots.push_back(sym);
      return true;
    };

    for (size_t k : unknown_idx) {
      auto& d = drivers[k];
      const auto& ud = d.member->as<slang::ast::UninstantiatedDefSymbol>();
      auto conns = ud.getPortConnections();
      auto names = ud.getPortNames();
      d.bb_outs.assign(conns.size(), false);
      for (size_t i = 0; i < conns.size(); ++i) {
        const auto* pe = unknown_conn_expr(conns[i]);
        if (pe == nullptr) {
          continue;
        }
        const auto& expr = *pe;
        std::vector<const slang::ast::ValueSymbol*> roots;
        const bool is_lvalue = lvalue_roots(expr, roots) && !roots.empty();

        const std::string pname = i < names.size() && !names[i].empty() ? std::string(names[i]) : std::to_string(i);
        auto conn_desc = [&]() {
          return std::string("port '") + pname + "' of blackbox instance '" + std::string(ud.name) + "' ('" + std::string(ud.definitionName) + "')";
        };

        bool in_conf = !is_lvalue;  // a computed rvalue can only be an input
        bool out_conf = false;
        const slang::ast::UninstantiatedDefSymbol* bb_peer = nullptr;
        for (const auto* r : roots) {
          if (input_syms_.contains(r) || driven.contains(r)) {
            in_conf = true;
          } else if (auto it = bb_claimed.find(r); it != bb_claimed.end()) {
            bb_peer = it->second;
          } else if (read_by_known.contains(r) || output_syms_.contains(r)) {
            out_conf = true;
          }
        }

        bool is_out;
        if (in_conf) {  // a written net cannot be a blackbox output
          is_out = false;
          if (out_conf) {
            emit_warning(expr.sourceRange, "unknown-module-dir-guess", "io",
                         "mixed direction evidence for " + conn_desc() + " (parts of the connection are written, parts only read) — assuming an input");
          }
        } else if (bb_peer != nullptr) {
          is_out = false;
          emit_warning(expr.sourceRange, "unknown-module-dir-guess", "io",
                       "direction of " + conn_desc() + " cannot be inferred: the net only connects blackboxes — assuming '"
                           + std::string(bb_peer->definitionName) + "' (instance '" + std::string(bb_peer->name) + "') drives it and this is an input");
        } else if (out_conf) {
          is_out = true;
        } else {
          is_out = true;  // undriven and unread: nothing known to contradict either way
          emit_warning(expr.sourceRange, "unknown-module-dir-guess", "io",
                       "direction of " + conn_desc()
                           + " cannot be inferred (the net is neither driven nor read in this module) — assuming an "
                             "output");
        }

        if (is_out) {
          d.bb_outs[i] = true;
          Dep_collector dc;
          dc.note_lhs(expr);  // writes the roots; select indices become reads
          d.reads.insert(dc.reads.begin(), dc.reads.end());
          d.writes.insert(dc.writes.begin(), dc.writes.end());
          for (const auto* r : roots) {
            bb_claimed.emplace(r, &ud);
          }
        } else {
          Dep_collector dc;
          expr.visit(dc);
          d.reads.insert(dc.reads.begin(), dc.reads.end());
        }
      }
    }
  }

  // Nets with several writers and the companions of the nets that can release are wires, resolved at the end of the
  // module: no driver writes them in order.
  declare_release_nets(scope);
  for (auto& d : drivers) {
    absl::erase_if(d.writes, [this](const auto* sym) { return is_shared_net(*sym); });
  }

  // ── pass 2: dependency edges. A read of a wire depends on every driver
  // writing it; reads of regs (q pins), inputs, and locals are order-free.
  // Co-writers of one wire (partial writers) keep source order instead of an
  // edge (the RMW chain is order-stable and a cycle otherwise).
  absl::flat_hash_map<const slang::ast::ValueSymbol*, std::vector<size_t>> writers_of;
  for (size_t i = 0; i < drivers.size(); ++i) {
    for (const auto* w : drivers[i].writes) {
      writers_of[w].push_back(i);
    }
  }
  // A variable with a declaration initializer that NOTHING drives -- no
  // process, continuous assign or instance output -- holds that initializer
  // for good: `reg replace = 1'd0;` is the constant 0 (LiteX emits one per
  // disabled feature; Yosys folds it the same way). Declaring it with the
  // x-fill poison instead made every reader see `?`, and a `?` is free to
  // become 1: litedram's `we & (writable | replace)` FIFO write enables and
  // `& ~replace` level counters were synthesized as constants. Plain scalars
  // only, and only a known constant; anything else keeps the old diagnostic.
  for (const auto& [vs, init] : initialized_vars) {
    bool constant = false;
    if (!writers_of.contains(vs) && !reg_syms_.contains(vs) && !input_syms_.contains(vs) && !output_syms_.contains(vs) && is_plain_scalar_net(*vs)) {
      if (auto cv = try_eval_const_net(*init); cv && cv->isInteger() && !cv->integer().hasUnknown()) {
        undriven_init_[vs] = const_text(cv->integer());
        constant = true;
      }
    }
    // A combinational driver (an `always @(*)` or continuous assign; LiteX gives every comb-assigned reg an
    // initializer) rewrites the variable from its inputs, so the initializer is never observable in hardware and
    // ignoring it is exact, not a loss worth a warning (Yosys drops it silently too).
    const bool comb_driven = writers_of.contains(vs) && !reg_syms_.contains(vs);
    if (!constant && !comb_driven) {
      emit_warning(slang::SourceRange(vs->location, vs->location), "var-init-ignored", "unsupported",
                   std::string("initializer of '") + std::string(vs->name) + "' is ignored (initial-block semantics)");
    }
  }
  // Concurrent packed destinations are connections, not ordered RMW stores.
  // Resolve all writers before choosing this representation: a procedural or
  // dynamic writer keeps the existing path, and overlapping static drivers
  // must never acquire last-write-wins semantics through vector assembly.
  struct Packed_range {
    int64_t lo = 0;
    int64_t width = 0;
  };
  struct Packed_drivers {
    std::vector<Packed_range> ranges;
    bool partial = false;
  };
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Packed_drivers> packed_drivers;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> packed_ineligible;
  std::function<void(const slang::ast::Expression&)> collect_packed_target = [&](const slang::ast::Expression& expr) {
    if (expr.kind == ExpressionKind::Assignment) {
      collect_packed_target(expr.as<slang::ast::AssignmentExpression>().left());
      return;
    }
    if (expr.kind == ExpressionKind::Conversion) {
      collect_packed_target(expr.as<slang::ast::ConversionExpression>().operand());
      return;
    }
    if (expr.kind == ExpressionKind::Concatenation) {
      for (const auto* op : expr.as<slang::ast::ConcatenationExpression>().operands()) {
        collect_packed_target(*op);
      }
      return;
    }
    const auto* sym = lhs_base_symbol(expr);
    if (sym == nullptr) {
      Dep_collector dc;
      dc.note_lhs(expr);
      packed_ineligible.insert(dc.writes.begin(), dc.writes.end());
      return;
    }
    if (reg_syms_.contains(sym) || input_syms_.contains(sym) || !is_plain_scalar_net(*sym) || bundle_port_of(*sym) != nullptr || is_shared_net(*sym)
        || sym->getType().getBitWidth() <= 1) {
      packed_ineligible.insert(sym);
      return;
    }
    Packed_lv lv;
    const auto width = static_cast<int64_t>(sym->getType().getBitWidth());
    if (!resolve_packed_lvalue(expr, lv, true) || lv.base != sym || lv.const_off < 0 || lv.width <= 0 || lv.const_off + lv.width > width) {
      packed_ineligible.insert(sym);
      return;
    }
    auto& info = packed_drivers[sym];
    info.partial |= lv.width != width;
    info.ranges.push_back({lv.const_off, lv.width});
  };
  for (const auto& d : drivers) {
    if (d.member->kind == SymbolKind::ContinuousAssign) {
      collect_packed_target(d.member->as<slang::ast::ContinuousAssignSymbol>().getAssignment());
    } else if (d.member->kind == SymbolKind::Instance) {
      for (const auto* conn : d.member->as<slang::ast::InstanceSymbol>().getPortConnections()) {
        if (conn->port.kind != SymbolKind::Port || conn->getExpression() == nullptr) {
          continue;
        }
        const auto& conn_port = conn->port.as<slang::ast::PortSymbol>();
        auto direction = port_is_output(conn_port) ? slang::ast::ArgumentDirection::Out : conn_port.direction;
        if (direction == slang::ast::ArgumentDirection::Out) {
          collect_packed_target(*conn->getExpression());
        } else if (direction != slang::ast::ArgumentDirection::In) {
          Dep_collector dc;
          dc.note_lhs(*conn->getExpression());
          packed_ineligible.insert(dc.writes.begin(), dc.writes.end());
        }
      }
    } else {
      packed_ineligible.insert(d.writes.begin(), d.writes.end());
    }
  }
  for (const auto* sym : emit_ordered(packed_drivers)) {
    const auto& info = packed_drivers.at(sym);
    if (!info.partial || packed_ineligible.contains(sym)) {
      continue;
    }
    const auto ti = tinfo(sym->getType());
    std::vector<unsigned> counts(ti.bits, 0);
    for (const auto& r : info.ranges) {
      for (int64_t bit = r.lo; bit < r.lo + r.width; ++bit) {
        ++counts[bit];
      }
    }
    if (std::any_of(counts.begin(), counts.end(), [](unsigned n) { return n > 1; })) {
      continue;  // release_info refused these writers
    }
    auto& bits = packed_wire_bits_[sym];
    const auto name = lname_of(*sym);
    set_pending_loc(sym->location);
    for (size_t bit = 0; bit < counts.size(); ++bit) {
      // Bit `bit` of the net, named by the bus-expansion standard
      // (core/bus_name.hpp): `w[bit]`, quoted as one identifier.
      auto leaf = suffixed_ref_of(name, livehd::bus_name::bit("", static_cast<int64_t>(bit)));
      builder_.create_declare_stmts(leaf, "wire", "1", "0");
      if (counts[bit] == 0) {
        builder_.create_assign_stmts(leaf, "0ub?");
      }
      bits.push_back(std::move(leaf));
    }
    builder_.create_declare_stmts(name, "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
    declared_.insert(sym);
    wire_syms_.insert(sym);
    clear_pending_loc();
  }

  // Refine generated co-writers by constant element whenever every writer
  // selects exactly one distinct element. This admits root-first trees as
  // well as forward pipelines without giving their synthetic RMW reads an
  // ordering edge. Emission still accumulates all disjoint writes.
  std::vector<Element_reads> element_reads(drivers.size());
  std::vector<std::optional<int64_t>> element_writes(drivers.size());
  for (size_t i = 0; i < drivers.size(); ++i) {
    auto& reads = element_reads[i];
    reads.eval = [this](const slang::ast::Expression& e) { return try_eval_int(e); };
    const auto* member = drivers[i].member;
    if (member == nullptr) {
      continue;
    }
    if (member->kind == SymbolKind::ContinuousAssign) {
      const auto& raw = member->as<slang::ast::ContinuousAssignSymbol>().getAssignment();
      if (raw.kind != ExpressionKind::Assignment) {
        continue;
      }
      const auto& as = raw.as<slang::ast::AssignmentExpression>();
      as.right().visit(reads);
      if (as.left().kind == ExpressionKind::ElementSelect) {
        const auto& select = as.left().as<slang::ast::ElementSelectExpression>();
        if (select.value().kind == ExpressionKind::NamedValue || select.value().kind == ExpressionKind::HierarchicalValue) {
          element_writes[i] = try_eval_int(select.selector());
        }
      }
    } else if (member->kind == SymbolKind::Net) {
      if (auto* init = member->as<slang::ast::NetSymbol>().getInitializer()) {
        init->visit(reads);
      }
    } else {
      reads.whole.insert(drivers[i].reads.begin(), drivers[i].reads.end());
    }
  }
  absl::flat_hash_set<const slang::ast::ValueSymbol*> disjoint_elements;
  for (const auto& [net, writers] : writers_of) {
    absl::flat_hash_set<int64_t> indices;
    bool all_elements = true;
    for (size_t writer : writers) {
      if (!element_writes[writer] || !indices.insert(*element_writes[writer]).second) {
        all_elements = false;
        break;
      }
    }
    if (all_elements) {
      disjoint_elements.insert(net);
    }
  }
  std::vector<absl::flat_hash_set<size_t>> deps(drivers.size());
  for (size_t i = 0; i < drivers.size(); ++i) {
    for (const auto* r : drivers[i].reads) {
      if (reg_syms_.contains(r) || input_syms_.contains(r) || seq_out_nets.contains(r) || packed_wire_bits_.contains(r)) {
        continue;
      }
      auto it = writers_of.find(r);
      if (it == writers_of.end()) {
        continue;
      }
      const bool i_writes_r = drivers[i].writes.contains(r);
      if (disjoint_elements.contains(r) && !element_reads[i].whole.contains(r)) {
        auto selected = element_reads[i].elements.find(r);
        if (!drivers[i].rhs_reads.contains(r) || selected != element_reads[i].elements.end()) {
          if (selected != element_reads[i].elements.end()) {
            for (size_t writer : it->second) {
              if (writer != i && selected->second.contains(*element_writes[writer])) {
                deps[i].insert(writer);
              }
            }
          }
          continue;
        }
      }

      // A generated packed-array pipeline is commonly written as one partial
      // continuous assignment per stage:
      //
      //   assign stages[0]       = in;
      //   for (genvar s = 0; ...)
      //     assign stages[s + 1] = f(stages[s]);
      //   assign out             = stages[LAST];
      //
      // Symbol-only dependencies make every generated RHS helper depend on
      // EVERY `stages` writer while its stage writer depends on that helper.
      // That false SCC emits in source order, placing `out` before the loop and
      // binding it to the first SSA version. Keep the accumulator chain ordered
      // by source: a generated co-writer depends on the preceding writer, and
      // helper equations in the SAME generate instance observe that preceding
      // version. An external reader (such as `out`) still depends on all
      // writers and therefore sees the completed array.
      bool generated_co_writer = false;
      if (it->second.size() > 1) {
        for (size_t w : it->second) {
          if (!drivers[w].in_generate_loop || drivers[w].member == nullptr || drivers[w].member->kind != SymbolKind::ContinuousAssign
              || !drivers[w].writes.contains(r)) {
            continue;
          }
          generated_co_writer = true;
          break;
        }
      }
      if (generated_co_writer) {
        size_t prior_writer = SIZE_MAX;
        for (size_t w : it->second) {
          if (w < i && (prior_writer == SIZE_MAX || w > prior_writer)) {
            prior_writer = w;
          }
        }
        if (i_writes_r && drivers[i].in_generate_loop) {
          if (prior_writer != SIZE_MAX) {
            deps[i].insert(prior_writer);
          }
          continue;
        }
        // Net initializers inside a generate loop are separate Net drivers;
        // slang does not mark those as `in_generate_loop`, but their collected
        // prefix is the same as the stage's generated continuous writer.
        if (!i_writes_r && !drivers[i].prefix.empty()) {
          std::vector<size_t> same_generate_writers;
          for (size_t w : it->second) {
            if (w != i && drivers[w].prefix == drivers[i].prefix) {
              same_generate_writers.push_back(w);
            }
          }
          if (!same_generate_writers.empty()) {
            // A same-generate helper can either feed that iteration's writer
            // (`stage_in = stages[s]`; then `stages[s+1] = f(stage_in)`) or
            // read the value produced by a sibling assignment in the SAME
            // iteration (`next[i][j] = ... state[i][j]`; then
            // `state[i][j] = reg[i][j]`). Symbol-only dependencies used to
            // classify both as the first shape and made the latter read the
            // preceding iteration's partially-written accumulator (X for its
            // own lane). If a same-prefix writer consumes anything THIS
            // driver writes, it is the pipeline/helper shape and must remain
            // after this driver. Otherwise it is an independent producer of
            // the value being read, so order it first.
            bool feeds_same_prefix_writer = false;
            for (size_t w : same_generate_writers) {
              for (const auto* produced : drivers[i].writes) {
                if (drivers[w].reads.contains(produced)) {
                  feeds_same_prefix_writer = true;
                  break;
                }
              }
              if (feeds_same_prefix_writer) {
                break;
              }
            }
            if (!feeds_same_prefix_writer) {
              deps[i].insert(same_generate_writers.begin(), same_generate_writers.end());
              continue;
            }
            if (prior_writer != SIZE_MAX) {
              deps[i].insert(prior_writer);
            }
            continue;
          }
        }
      }
      for (size_t w : it->second) {
        if (w == i || i_writes_r) {
          continue;
        }
        deps[i].insert(w);
      }
    }
  }

  // The bits of an interface variable that a process here writes go on top of what an instance gives by way of a modport.
  std::vector<std::tuple<const slang::ast::ValueSymbol*, size_t, size_t>> on_top;  // the variable, the instance, the process
  for (size_t i = 0; i < drivers.size(); ++i) {
    for (const auto* net : drivers[i].modport_writes) {
      const auto writers = writers_of.find(net);
      for (const size_t w : writers == writers_of.end() ? std::vector<size_t>{} : writers->second) {
        if (w != i && !drivers[w].modport_writes.contains(net)) {
          on_top.emplace_back(net, i, w);
          deps[w].insert(i);
        }
      }
    }
  }

  // Drivers that share a net bit by bit. Pass 2 has no edge between two of
  // them, because at symbol granularity they look like a cycle; one that reads
  // a bit another one writes should still come after it. A runtime position
  // that may be such a bit is a wish only.
  struct Sharer {
    size_t driver;
    const Drive_bits* bits;
  };
  struct Shared_net {
    const slang::ast::ValueSymbol* net;
    std::vector<Sharer> writers;
  };
  std::vector<Shared_net> shared_nets;
  std::map<int64_t, Drive_bits> anywhere;  // by width: writers whose positions are not known
  for (const auto& [net, writers] : writers_of) {
    if (net == nullptr || writers.size() < 2 || (reg_syms_.contains(net) && !split_state_.contains(net)) || input_syms_.contains(net)
        || packed_wire_bits_.contains(net) || elaboration_counters_.contains(net) || is_shared_net(*net)
        || std::ranges::none_of(writers, [&](size_t w) { return drivers[w].reads.contains(net); })) {
      continue;
    }
    Shared_net shared{.net = net, .writers = {}};
    bool read = false;
    for (const size_t w : writers) {
      const auto* member = drivers[w].member;
      if (member->kind == SymbolKind::ProceduralBlock && state_part_of_.contains({net, &member->as<slang::ast::ProceduralBlockSymbol>()})) {
        continue;  // it reads the settled value and writes a register
      }
      const auto* bits = &drive_bits(*member, *net);
      if (bits->written().empty() && (member->kind == SymbolKind::Instance || member->kind == SymbolKind::UninstantiatedDef)) {
        const int64_t width = bit_layout_type(net->getType()) ? tinfo(net->getType()).bits : 1;
        auto& whole = anywhere[width];
        whole.moving.add(0, width);
        bits = &whole;
      }
      read = read || !bits->reads.empty() || !bits->scans.empty();
      shared.writers.push_back({w, bits});
    }
    if (read && shared.writers.size() > 1) {
      shared_nets.push_back(std::move(shared));
    }
  }
  std::ranges::sort(shared_nets, [](const auto& a, const auto& b) { return sym_emit_less(a.net, b.net); });
  enum Wait : uint8_t { on_nets, on_bits, on_positions };
  std::vector<std::array<size_t, 3>> waits(drivers.size(), {0, 0, 0});
  std::vector<std::vector<std::pair<size_t, Wait>>> waiters(drivers.size());
  const auto wait_for = [&](size_t i, size_t writer, Wait kind) {
    ++waits[i][kind];
    waiters[writer].emplace_back(i, kind);
  };
  for (size_t i = 0; i < drivers.size(); ++i) {
    for (const size_t writer : deps[i]) {
      wait_for(i, writer, on_nets);
    }
  }
  int64_t edge_budget = int64_t{1} << 20;
  for (const auto& shared : shared_nets) {
    struct Span {
      int64_t lo;
      int64_t hi;
      size_t driver;
      int64_t reach;  // the furthest `hi` up to here
    };
    std::vector<Span> fixed;
    std::vector<Span> moving;
    for (const auto& w : shared.writers) {
      for (const auto& [lo, hi] : w.bits->fixed.at) {
        fixed.push_back({lo, hi, w.driver, 0});
      }
      for (const auto& [lo, hi] : w.bits->moving.at) {
        moving.push_back({lo, hi, w.driver, 0});
      }
    }
    for (auto* spans : {&fixed, &moving}) {
      std::ranges::sort(*spans, [](const auto& a, const auto& b) { return std::tie(a.lo, a.hi, a.driver) < std::tie(b.lo, b.hi, b.driver); });
      int64_t reach = 0;
      for (auto& span : *spans) {
        reach = std::max(reach, span.hi);
        span.reach = reach;
      }
    }
    const bool scalar = is_plain_scalar_net(*shared.net);
    for (const auto& r : shared.writers) {
      if (scalar && drivers[r.driver].member->kind != SymbolKind::ProceduralBlock) {
        continue;  // connections of bits: each is a wire of its own, or reads the settled net
      }
      std::set<std::pair<size_t, Wait>> found;
      const auto look = [&](Bit_ranges bits, const std::vector<Span>& spans, Wait kind) {
        bits.remove(r.bits->fixed);
        for (const auto& [lo, hi] : bits.at) {
          auto it = std::ranges::lower_bound(spans, hi, {}, &Span::lo);
          while (it != spans.begin() && (--it)->reach > lo && --edge_budget >= 0) {
            if (it->hi > lo && it->driver != r.driver) {
              found.emplace(it->driver, kind);
            }
          }
        }
      };
      look(r.bits->reads, fixed, on_bits);
      look(r.bits->reads, moving, on_positions);
      look(r.bits->scans, fixed, on_positions);
      look(r.bits->scans, moving, on_positions);
      for (const auto& [writer, kind] : found) {
        wait_for(r.driver, writer, kind);
      }
    }
  }

  // ── pass 3: stable Kahn (ready drivers emit in source order) ──────────────
  // Where the drivers wait for each other, the positions give way first and the bits next.
  std::vector<size_t> order;
  std::vector<bool> emitted(drivers.size(), false);
  std::array<std::set<size_t>, 3> ready;  // waiting for nothing, for positions only, for no net
  const auto level = [&](size_t i) -> size_t { return waits[i][on_nets] != 0 ? 3 : waits[i][on_bits] != 0 ? 2 : waits[i][on_positions] != 0 ? 1 : 0; };
  for (size_t i = 0; i < drivers.size(); ++i) {
    if (level(i) < ready.size()) {
      ready[level(i)].insert(i);
    }
  }
  for (size_t next = 0;;) {
    const auto candidates = std::ranges::find_if(ready, [](const auto& set) { return !set.empty(); });
    if (candidates == ready.end()) {
      break;
    }
    auto it = candidates->lower_bound(next);
    it = it == candidates->end() ? candidates->begin() : it;
    const size_t i = *it;
    candidates->erase(it);
    order.push_back(i);
    emitted[i] = true;
    next = i + 1;
    for (const auto& [reader, kind] : waiters[i]) {
      const auto before = level(reader);
      --waits[reader][kind];
      if (const auto after = level(reader); !emitted[reader] && after != before) {
        if (before < ready.size()) {
          ready[before].erase(reader);
        }
        ready[after].insert(reader);
      }
    }
  }
  std::vector<size_t> cyclic;
  for (size_t i = 0; i < drivers.size(); ++i) {
    if (!emitted[i]) {
      cyclic.push_back(i);
    }
  }
  // ── wire classification: BACK-EDGE ONLY ────────────────────────────────────
  // A net needs `wire` (single-driver, position-independent read) ONLY when one
  // of its readers emits BEFORE its first writer in the final emission order
  // (`order` then `cyclic`) — a genuine read-before-write. Every other net is
  // written before it is read, so it stays `mut`/`const`.
  //
  // This replaces the old "every net written by ANY cyclic driver becomes a
  // wire". Instances are modeled coarsely (one node, every output assumed to
  // depend on every input), so a datapath of always-blocks + instances fuses
  // into one big false SCC; the old rule then promoted the WHOLE SCC to `wire`
  // (txfma_e2: 16 nets, incl. `e_1_tk_f2a_h` which is single-writer and written
  // before its only reader). The back-edge test keeps `wire` for exactly the
  // true feedback nets and drops the rest to `mut`. State instance outputs
  // (seq_out_nets) fold in: their deps back-edges were dropped so the topo order
  // may place a reader first — the same position check catches precisely those,
  // instead of blanket-wiring every registered output.
  std::vector<std::vector<std::pair<const slang::ast::ValueSymbol*, Bit_ranges>>> late(drivers.size());
  {
    std::vector<size_t> pos(drivers.size(), 0);
    size_t p = 0;
    for (size_t i : order) {
      pos[i] = p++;
    }
    for (size_t i : cyclic) {
      pos[i] = p++;
    }
    std::ranges::sort(on_top, [](const auto& a, const auto& b) { return sym_emit_less(std::get<0>(a), std::get<0>(b)); });
    for (const auto& [net, instance, process] : on_top) {
      if (reg_syms_.contains(net) || pos[process] < pos[instance]) {
        emit_unsupported(net->location, "unsupported-shared-net",
                         absl::StrCat("an instance drives some bits of the interface variable '", net->name, "' and a process here the others"),
                         "give the bits that each of them drives a variable of their own");
        break;
      }
    }
    absl::flat_hash_map<const slang::ast::ValueSymbol*, std::vector<size_t>> readers_of;
    for (size_t i = 0; i < drivers.size(); ++i) {
      for (const auto* r : drivers[i].reads) {
        readers_of[r].push_back(i);
      }
    }
    for (const auto& [net, ws] : writers_of) {
      if (net == nullptr || reg_syms_.contains(net) || input_syms_.contains(net)) {
        continue;
      }
      // Only a MODULE-LEVEL net can be a wire; a procedural-block-local var has
      // no stable cut driver and keeps its `mut` poison-init.
      if (!is_module_level(*net)) {
        continue;
      }
      // A consumer must see every concurrent field/slice driver, including
      // one emitted after an earlier writer of another field of the same net.
      size_t wpos = 0;
      for (size_t w : ws) {
        wpos = std::max(wpos, pos[w]);
      }
      auto rit = readers_of.find(net);
      if (rit == readers_of.end()) {
        continue;  // never read → no read-before-write
      }
      for (size_t r : rit->second) {
        // A driver that also writes `net` normally reads its own prior/poison
        // value intra-block (RMW), which is not a cross-driver early read.
        // There is one important exception: an INSTANCE may feed one of its
        // pure flop/latch outputs back into one of its inputs. The output
        // is a state-q cut, so this is not a combinational loop, and the input
        // must read the resolved instance-output net.  Leaving it as a `mut`
        // snapshots the poison initializer while lower_instance is building
        // the input arguments; the later output binding cannot repair that
        // already-created SSA value (minion intpipe_mul_div_ctl's
        // mdctl_dw_2q feedback became a permanent `0ub?`).  A `wire` buffer is
        // exactly the position-independent representation for this legal
        // state feedback.
        if (drivers[r].writes.contains(net)) {
          if (seq_out_nets.contains(net) || (drivers[r].member != nullptr && drivers[r].member->kind == SymbolKind::Instance)) {
            wire_syms_.insert(net);
            continue;  // NOT `break`: a LATER reader may still be a resolvable split driver
          }
          if (drivers[r].member != nullptr && drivers[r].member->kind == SymbolKind::ContinuousAssign && !drivers[r].in_generate_loop
              && drivers[r].rhs_reads.contains(net) && ws.size() > 1) {
            const auto& asg = drivers[r].member->as<slang::ast::ContinuousAssignSymbol>().getAssignment();
            if (asg.kind == ExpressionKind::Assignment) {
              const auto* lhs = &asg.as<slang::ast::AssignmentExpression>().left();
              while (lhs->kind == ExpressionKind::Conversion) {
                lhs = &lhs->as<slang::ast::ConversionExpression>().operand();
              }
              if (lhs->kind != ExpressionKind::NamedValue && lhs->kind != ExpressionKind::HierarchicalValue) {
                // Continuous assigns are concurrent. Represent an ordinary
                // split net as one resolved wire around a mut accumulator so
                // every RHS observes the complete set of sibling drivers.
                wire_syms_.insert(net);
                resolved_cont_selfrefs.insert(net);
                break;
              }
            }
          }
          continue;
        }
        // A plain early read only needs `wire`; keep scanning, because a LATER
        // reader may be the split self-referential continuous driver that also
        // needs `resolved_cont_selfrefs`. Bailing out here on the FIRST match
        // made the classification depend on driver index order and silently
        // left those drivers on the old source-ordered (miscompiling) path.
        if (pos[r] < wpos) {
          wire_syms_.insert(net);
          continue;
        }
      }
    }
    // Drivers are concurrent: one that writes part of a net and reads a bit
    // that a driver emitted after it writes needs the settled value of that bit.
    for (auto& [net, writers] : shared_nets) {
      std::ranges::sort(writers, [&pos](const auto& a, const auto& b) { return pos[a.driver] > pos[b.driver]; });
      Bit_ranges later_fixed;
      Bit_ranges later_moving;
      for (const auto& w : writers) {
        auto read = w.bits->reads;
        read.add(w.bits->scans);
        auto bits = read;
        bits.keep(later_fixed);
        bits.remove(w.bits->fixed);
        read.keep(later_moving);
        read.remove(w.bits->written());
        bits.add(read);
        if (!bits.empty()) {
          late[w.driver].emplace_back(net, std::move(bits));
          if (!split_state_.contains(net) && is_module_level(*net)) {
            wire_syms_.insert(net);
          }
        }
        later_fixed.add(w.bits->fixed);
        later_moving.add(w.bits->moving);
      }
    }
  }

  // ── edge-sensitivity nets are wires ────────────────────────────────────────
  // A DERIVED net named in an always_ff edge list (`negedge rst_int_ni`, a
  // gated clock) becomes a reg ATTR reference (`reset_pin=net`,
  // `clock_pin=net`). Attr semantics are net-like — the ref must bind the
  // RESOLVED value, never an SSA version. As a `mut` the net carries a poison
  // store plus its driver store, and the attr ref downstream binds the FIRST
  // version — prim_rst_sync's reset_pin resolved to the poison and the flop
  // lost its async reset entirely (`if (2'sb0?)` in the lowered Verilog, only
  // on the GRAPHS flow: the pyrope round-trip happened to re-declare the net
  // `wire`). Classify every such net a `wire` (single-driver; the split below
  // handles a multiply-written one), so both flows carry the same
  // unambiguous single-name net.
  {
    std::function<void(const slang::ast::Scope&)> scan_edges = [&](const slang::ast::Scope& sc) {
      for (const auto& member : sc.members()) {
        if (visit_generate_scope(member, scan_edges)) {
          continue;
        }
        if (member.kind != SymbolKind::ProceduralBlock) {
          continue;
        }
        const auto& pbs = member.as<slang::ast::ProceduralBlockSymbol>();
        if (pbs.procedureKind != slang::ast::ProceduralBlockKind::Always && pbs.procedureKind != slang::ast::ProceduralBlockKind::AlwaysFF) {
          continue;
        }
        const auto& stmt = pbs.getBody();
        if (stmt.kind != StatementKind::Timed) {
          continue;
        }
        auto note_edge_net = [&](const slang::ast::TimingControl& tc) {
          if (tc.kind != slang::ast::TimingControlKind::SignalEvent) {
            return;
          }
          const auto& sev = tc.as<slang::ast::SignalEventControl>();
          if (sev.edge != slang::ast::EdgeKind::PosEdge && sev.edge != slang::ast::EdgeKind::NegEdge) {
            return;
          }
          if (sev.expr.kind != ExpressionKind::NamedValue) {
            return;
          }
          const auto& sym = sev.expr.as<slang::ast::NamedValueExpression>().symbol;
          if (input_syms_.contains(&sym) || reg_syms_.contains(&sym) || declared_.contains(&sym) || wire_syms_.contains(&sym)) {
            return;  // ports/regs are already order-free names; pre-declared nets keep their form
          }
          if (!is_plain_scalar_net(sym)) {
            return;  // plain scalar nets only (an edge source is 1-bit in practice)
          }
          if (is_module_level(sym)) {
            wire_syms_.insert(&sym);
          }
        };
        const auto& timing = stmt.as<slang::ast::TimedStatement>().timing;
        if (timing.kind == slang::ast::TimingControlKind::EventList) {
          for (const auto* ev : timing.as<slang::ast::EventListControl>().events) {
            note_edge_net(*ev);
          }
        } else {
          note_edge_net(timing);
        }
      }
    };
    scan_edges(scope);
  }

  // ── wire SPLIT setup: a MULTIPLY-written wire needs a mut accumulator ───────
  // A wire net stored more than once cannot be a single-driver wire. Split it:
  // writes accumulate into `mut <net>__wtmp` (program-order last-wins), a final
  // `<net> = <net>__wtmp` bridge is the wire's ONE driver, and cross-driver
  // reads through the wire see the resolved value. A wire stored at most once
  // keeps the plain single-driver form (a continuous-assign / one instance
  // output / one store).
  //
  // These three live OUTSIDE the block: the struct pre-declare further down
  // reuses the same "is a plain single-driver wire valid here?" test.
  absl::flat_hash_map<const slang::ast::ValueSymbol*, int> store_counts;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> partial_writes;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> proc_written;  // written by an always block
  absl::flat_hash_set<const slang::ast::ValueSymbol*> definite_proc_written;
  {
    for (const auto& d : drivers) {
      Store_counter sc;
      sc.counts = &store_counts;
      sc.partial = &partial_writes;
      sc.called = [this](const slang::ast::SubroutineSymbol& sub, Store_counter& caller) {
        for (const auto& [sym, bits] : drive_map(sub)) {
          if (!bits.written().empty()) {
            ++(*caller.counts)[sym];
            caller.partial->insert(sym);
          }
        }
      };
      if (d.member->kind == SymbolKind::ProceduralBlock) {
        // A procedural write can be CONDITIONAL (an `if` with no covering else
        // leaves the net undriven on some path) — a plain wire is then
        // "incompletely driven". Splitting gives the accumulator a poison init
        // that supplies X on the uncovered path, exactly like a comb `mut`.
        proc_written.insert(d.writes.begin(), d.writes.end());
        const auto& pbs = d.member->as<slang::ast::ProceduralBlockSymbol>();
        pbs.getBody().visit(sc);
        // STRICT: the wire promotion below treats "definitely written" as a
        // licence to drop the accumulator, so it needs the proof, not the
        // latch analysis' bias-to-combinational guess (which calls a store
        // under an unmodelled statement — a loop, a `case … matches` — definite).
        definite_blocking_writes(
            pbs.getBody(), definite_proc_written, [this](const auto& c) { return case_is_exhaustive(c); },
            /*strict=*/true);
      } else if (d.member->kind == SymbolKind::ContinuousAssign) {
        d.member->as<slang::ast::ContinuousAssignSymbol>().getAssignment().visit(sc);
      } else if (d.member->kind == SymbolKind::Instance) {
        // An instance OUTPUT wired through a slice/select (`.p(net[2:0])`) is a
        // partial (set_mask) driver of `net`, so `net` cannot be a plain
        // single-driver wire — split it (the Store_counter scan above does not
        // see instance connections).
        for (const auto* conn : d.member->as<slang::ast::InstanceSymbol>().getPortConnections()) {
          const auto* expr = conn->getExpression();
          if (expr == nullptr || conn->port.kind != SymbolKind::Port || !port_is_output(conn->port.as<slang::ast::PortSymbol>())) {
            continue;
          }
          const auto* t = expr;
          t = &slang_release::output_target(*t);
          while (t->kind == ExpressionKind::Conversion) {
            t = &t->as<slang::ast::ConversionExpression>().operand();
          }
          if (t->kind != ExpressionKind::NamedValue && t->kind != ExpressionKind::HierarchicalValue) {
            if (const auto* s = lhs_base_symbol(*t)) {
              partial_writes.insert(s);
            }
          }
        }
      } else if (d.member->kind == SymbolKind::PrimitiveInstance) {
        // Same rule for a built-in gate: `and g(net[0], a, b)` is a partial
        // (set_mask) driver of `net`. Without this a net driven only by gate
        // terminals on individual bits would look like a plain single-driver
        // whole wire (the Store_counter scan does not see gate terminals, and
        // one gate keeps writers_of at a single driver).
        const auto& primitive = d.member->as<slang::ast::PrimitiveInstanceSymbol>();
        const auto ports = primitive.getPortConnections();
        const size_t outputs = slang_release::gate_outputs(primitive).value_or(0);
        for (size_t i = 0; i < outputs && i < ports.size(); ++i) {
          const auto* t = ports[i];
          if (t == nullptr) {
            continue;
          }
          t = &slang_release::output_target(*t);
          while (t->kind == ExpressionKind::Conversion) {
            t = &t->as<slang::ast::ConversionExpression>().operand();
          }
          if (t->kind != ExpressionKind::NamedValue && t->kind != ExpressionKind::HierarchicalValue) {
            if (const auto* s = lhs_base_symbol(*t)) {
              partial_writes.insert(s);
            }
          }
        }
      }
    }
    // A synthesis-style always_comb is a simultaneous combinational equation
    // system, even when cgen's stable node order prints a temporary's consumer
    // before its producer in the block.  Model a scalar that is both read and
    // written by one procedure as a resolved wire when the procedure proves one
    // unconditional whole write.  Otherwise the early read binds to the mut's
    // poison initializer and stays X forever on the Verilog -> Pyrope round
    // trip (ExeUnitImp_4: `_Alu_io_in_ready = get_mask; get_mask = Alu.ready`).
    //
    // The strict definite-write and single-store guards preserve procedural
    // accumulator semantics: conditional, partial, and multiply-written values
    // still use the split mut below.  A true `x = x + 1` becomes an honest
    // combinational wire loop and is refused downstream instead of silently
    // reading an invented previous activation.
    for (const auto& d : drivers) {
      if (d.member->kind != SymbolKind::ProceduralBlock) {
        continue;
      }
      for (const auto* sym : d.reads) {
        if (sym == nullptr || !d.writes.contains(sym) || !definite_proc_written.contains(sym) || partial_writes.contains(sym)) {
          continue;
        }
        auto scit = store_counts.find(sym);
        if (scit == store_counts.end() || scit->second != 1 || reg_syms_.contains(sym) || input_syms_.contains(sym)) {
          continue;
        }
        if (is_module_level(*sym) && is_plain_scalar_net(*sym)) {
          wire_syms_.insert(sym);
        }
      }
    }
    // wire_syms_ is pointer-keyed: linearize before this loop mints `__wtmp`
    // names — the order decides `lname_of`'s `_sN` numbering.
    for (const auto* wsym : emit_ordered(wire_syms_)) {
      const auto* vs = wsym->as_if<slang::ast::ValueSymbol>();
      if (vs == nullptr || packed_wire_bits_.contains(vs) || release_wires_.contains(vs)) {
        continue;
      }
      // The split is a PLAIN-SCALAR device (a `mut` accumulator with a scalar
      // poison, whole/bit-slice writes). Skip anything with FIELDS or its own
      // machinery: a struct/union (per-field bundle OR flat-bus — both take
      // whole+field writes a scalar poison would mistype), a flat-port/memory
      // net, a non-integral type — and a bundle port, which a packed-VECTOR
      // bundle makes a plain integral, so it needs its own check.
      if (!is_plain_scalar_net(*vs) || bundle_port_of(*vs) != nullptr) {
        continue;
      }
      // Split when the net has more than one DRIVER (co-writers across blocks,
      // or an instance output plus a proc — writers_of counts every driver kind,
      // which the store-counter's proc/assign-only scan misses) OR more than one
      // STORE within a driver (a case + priority-if / bit-slice chain). Either
      // way a single-driver wire is impossible.
      auto wit = writers_of.find(vs);
      const int driver_count = wit != writers_of.end() ? static_cast<int>(wit->second.size()) : 0;
      auto scit = store_counts.find(vs);
      const int store_count = scit != store_counts.end() ? scit->second : 0;
      if (driver_count <= 1 && store_count <= 1 && !partial_writes.contains(vs) && (!proc_written.contains(vs) || definite_proc_written.contains(vs))) {
        continue;  // one non-procedural driver, one WHOLE store: a plain wire is fine
      }
      // Readable, unique accumulator name derived from the wire's lname.
      wire_split_tmp_[wsym] = suffixed_ref_of(lname_of(*vs), "__wtmp");
    }
    // FLATTENED-AGGREGATE split: a wire-classified local whose representation
    // is a single flattened MUT bus (declare_unpacked's flatten branch:
    // flat_port_syms_ AND mem_syms_, pre-declared in lower_module BEFORE this
    // classification could run). The scalar loop above skipped it, but its
    // reads are exactly as position-dependent as a scalar's: a merge driver
    // sorted before the writers reads the bus's INITIAL value
    // (miss_handler_unit's `writeback_req_o |= mh_wb_req[i]` read mh_wb_req
    // before the child instances wrote it). The existing mut IS the
    // accumulator; readers are re-pointed to a fresh `<name>__wnet` wire whose
    // single driver is the end-of-module bridge, and a WRITER driver's
    // emission swaps back to the mut (the generic wire_split_tmp_ machinery,
    // with the split's naming inverted — the pre-declared mut cannot become
    // the wire). Split unconditionally: the bridge is always the wire's one
    // driver, so the driver/store-count refinements don't apply.
    // An array with more dimensions is no such bus: its element stores and
    // reads run in program order. One that a driver reads before another one
    // has written it becomes a flat value, which has a settled form.
    for (const auto* vs : std::exchange(undecided_arrays_, {})) {
      if (wire_syms_.contains(vs) && bit_layout_type(vs->getType()) && tinfo(vs->getType()).bits <= kMaxFlatArrayBits) {
        flat_array_syms_.insert(vs);
      }
      declare_value_symbol(*vs, /*force_reg=*/false);
    }
    for (const auto* wsym : emit_ordered(wire_syms_)) {
      const auto* vs = wsym->as_if<slang::ast::ValueSymbol>();
      // A RUNTIME-indexed combinational 1-D array is not pre-declared in
      // lower_module (only aggregate or constant-indexed ones are), so it is
      // still undeclared here and would be declared lazily at its first use as
      // a plain flat `mut` — skipping this split. A reader sorted ahead of the
      // writer (a cross-process combinational cycle keeps source order) then
      // read the poison initializer and tolg wired it nil: minion's
      // `uc_load_id_q <= uc_load_id_d` flop latched X forever. Declare it now
      // (it takes declare_unpacked's flatten branch, at module top) so the
      // split below applies exactly as for a pre-declared bus.
      if (vs != nullptr && !wire_split_tmp_.contains(wsym) && !declared_.contains(wsym) && is_module_level(*vs) && !reg_syms_.contains(vs)
          && !input_syms_.contains(vs) && !output_syms_.contains(vs) && !mem_init_vals_.contains(vs)) {
        const auto& ct = vs->getType().getCanonicalType();
        if (ct.kind == slang::ast::SymbolKind::FixedSizeUnpackedArrayType) {
          const auto& elem = ct.as<slang::ast::FixedSizeUnpackedArrayType>().elementType.getCanonicalType();
          if (elem.kind != slang::ast::SymbolKind::FixedSizeUnpackedArrayType && elem.isIntegral()) {
            if (keeps_array_form(*vs) && tinfo(vs->getType()).bits <= kMaxFlatArrayBits) {
              flat_array_syms_.insert(vs);
            }
            declare_value_symbol(*vs, /*force_reg=*/false);
          }
        }
      }
      if (vs == nullptr || wire_split_tmp_.contains(wsym) || !declared_.contains(wsym)) {
        continue;
      }
      if (!((flat_port_syms_.contains(vs) && mem_syms_.contains(vs) && mem_info_.contains(vs)) || flat_array_syms_.contains(vs)) || input_syms_.contains(vs)
          || output_syms_.contains(vs)) {
        continue;  // only local flattened buses (ports/memories keep their paths)
      }
      std::string orig = lname_of(*vs);
      std::string wnet = suffixed_ref_of(orig, "__wnet");
      wire_split_tmp_[wsym] = std::move(orig);  // accumulator = the pre-declared mut
      wire_split_flat_.insert(wsym);
      sym_lname_[wsym] = std::move(wnet);  // readers resolve through the wire
    }
  }

  for (const auto* sym : emit_ordered(interface_signals_)) {
    if (!declared_.contains(sym) && !wire_split_tmp_.contains(sym)) {
      declare_value_symbol(*sym, false);
    }
  }

  // ── struct pre-declare (moved down from lower_module) ──────────────────────
  // A module-scope STRUCT variable's leaf declares must land at module top (a
  // lazy declare would emit them inside the first use's if/uif arm — see the
  // note at the array pre-declare in lower_module), but declare_struct_leaves
  // reads `wire_syms_`, so it cannot run before the classification above.
  // Doing it there locked EVERY struct net into `mut`; a `mut` binds nothing in
  // tolg until its first store, so a reader the dataflow sort placed ahead of
  // the writer resolved to nil and the connection was silently severed
  // (`unresolved ref 'id_vpu_core_ctrl.<leaf>'`, 428 leaves in minion, emitted
  // as `65'sb1????…` in the netlist).
  //
  // A single whole store can directly drive wire leaves. Partial/multiple
  // stores need mutable field accumulators bridged to resolved wire leaves,
  // preserving blocking order inside a driver and concurrency between drivers.
  for (const auto& member : scope.members()) {
    if (member.kind != SymbolKind::Variable) {
      continue;
    }
    const auto& vsym = member.as<slang::ast::VariableSymbol>();
    if (reg_syms_.contains(&vsym) || declared_.contains(&vsym)) {
      continue;
    }
    if (!vsym.getType().getCanonicalType().isStruct()) {
      continue;
    }
    bool split_struct = false;
    bool split_flat = false;
    if (wire_syms_.contains(&vsym)) {
      auto wit = writers_of.find(&vsym);
      const int driver_count = wit != writers_of.end() ? static_cast<int>(wit->second.size()) : 0;
      auto scit = store_counts.find(&vsym);
      const int store_count = scit != store_counts.end() ? scit->second : 0;
      if (driver_count > 1 || store_count > 1 || partial_writes.contains(&vsym) || (proc_written.contains(&vsym) && !definite_proc_written.contains(&vsym))
          || wire_split_tmp_.contains(&vsym)) {
        split_struct = is_scalar_struct_var(vsym);
        split_flat = !split_struct && !wire_split_tmp_.contains(&vsym) && is_module_level(vsym) && (vsym.getType().isIntegral() || held_as_bits(vsym));
        wire_syms_.erase(&vsym);  // writes retain procedural accumulator semantics
      }
    }
    declare_value_symbol(vsym, /*force_reg=*/false);
    if (split_flat && declared_.contains(&vsym)) {
      std::string orig = lname_of(vsym);
      std::string wnet = suffixed_ref_of(orig, "__wnet");
      wire_split_tmp_[&vsym] = std::move(orig);
      wire_split_flat_.insert(&vsym);
      sym_lname_[&vsym] = std::move(wnet);
    }
    if (split_struct) {
      const auto accumulator = lname_of(vsym);
      const auto resolved = unique_suffixed(accumulator, "__resolved");
      const auto fields = struct_var_info_.at(&vsym).fields;
      for (const auto& f : fields) {
        builder_.create_declare_stmts(absl::StrCat(resolved, ".", f.name), "wire", int_max_str(f.bits, f.is_signed), int_min_str(f.bits, f.is_signed));
      }
      struct_split_tmp_.emplace(&vsym, accumulator);
      sym_lname_[&vsym] = resolved;
    }
  }

  // ── hoist every WIRE-classified scalar declare to module top ───────────────
  // Same hazard as the regs hoisted in lower_module: the declare is otherwise
  // emitted lazily at first use, and when that use sits in an if/case arm the
  // `wire` declare lands INSIDE the arm — lower_branch then rolls the binding
  // back at arm exit, so a sibling arm's read finds nothing
  // (minion_dcache_cache_op_unit's clear_line). Module-top is where the buffer
  // belongs; wire reads are position-independent by construction, so hoisting
  // cannot change any value. Skips split wires (pass 4's preamble declares
  // those, and it sets `declared_` precisely to suppress this) and anything
  // with its own aggregate machinery.
  for (const auto& member : scope.members()) {
    if (member.kind != SymbolKind::Variable && member.kind != SymbolKind::Net) {
      continue;
    }
    const auto& vsym = member.as<slang::ast::ValueSymbol>();
    if (!wire_syms_.contains(&vsym) || declared_.contains(&vsym) || reg_syms_.contains(&vsym) || wire_split_tmp_.contains(&vsym)) {
      continue;
    }
    declare_value_symbol(vsym, /*force_reg=*/false);
  }
  {
    std::function<void(const slang::ast::Scope&, bool)> hoist_wires = [&](const slang::ast::Scope& sc, bool in_genblock) {
      for (const auto& member : sc.members()) {
        if (member.kind == SymbolKind::GenerateBlock) {
          const auto& gen = member.as<slang::ast::GenerateBlockSymbol>();
          if (gen.isUninstantiated) {
            continue;
          }
          auto saved_prefix = genblk_prefix_;
          if (!gen.name.empty() || gen.getParentScope()->asSymbol().kind != SymbolKind::GenerateBlockArray) {
            genblk_prefix_ = absl::StrCat(genblk_prefix_, gen.getExternalName(), "_");
          }
          hoist_wires(gen, true);
          genblk_prefix_ = saved_prefix;
          continue;
        }
        if (member.kind == SymbolKind::GenerateBlockArray) {
          const auto& arr = member.as<slang::ast::GenerateBlockArraySymbol>();
          auto saved_prefix = genblk_prefix_;
          for (const auto* entry : arr.entries) {
            std::string idx_txt = entry->arrayIndex != nullptr ? entry->arrayIndex->toString() : std::to_string(entry->constructIndex);
            genblk_prefix_ = absl::StrCat(saved_prefix, arr.getExternalName(), "_", idx_txt, "_");
            hoist_wires(*entry, true);
          }
          genblk_prefix_ = saved_prefix;
          continue;
        }
        if (!in_genblock || (member.kind != SymbolKind::Variable && member.kind != SymbolKind::Net)) {
          continue;
        }
        const auto& vsym = member.as<slang::ast::ValueSymbol>();
        if (!wire_syms_.contains(&vsym) || declared_.contains(&vsym) || reg_syms_.contains(&vsym) || wire_split_tmp_.contains(&vsym)) {
          continue;
        }
        declare_value_symbol(vsym, false);
      }
    };
    hoist_wires(scope, false);
  }

  // ── hoist every remaining WRITTEN local's `mut` declare to module top ──────
  // The last lazy-declare hazard. A plain packed local that is neither a reg,
  // a wire, nor an aggregate has no pre-declare at all: it is declared at its
  // FIRST TOUCH, and that touch can sit inside an if/case arm. cvfpu's
  // fpnew_opgroup_multifmt_slice writes `local_operands[i]` from an unrolled
  // `for` body's `if (i == 2) … else …`, so the declare landed in the THEN arm.
  // Two failures follow: the SIBLING arm's write targets a name that is no
  // longer bound (lower_branch rolls an in-arm declare's binding back at arm
  // exit), and — because `i == 2` is comptime-false on the first iteration —
  // upass DELETES the dead arm together with the declare inside it, so nothing
  // declares the net at ALL ("assignment to undeclared variable
  // 'gen_num_lanes_0_active_lane_local_operands'" when the emitted Pyrope is
  // recompiled). Module top is where a `mut` accumulator belongs, exactly as
  // for the regs/arrays/structs/wires hoisted above: the declare carries only
  // the x-fill poison (`= 0sb?`), which every writer overwrites, so moving it
  // ahead of the drivers cannot change a value.
  //
  // Scalars-only and WRITTEN-only, to keep the blast radius at the class that
  // is actually broken: an aggregate rides its own pre-declare machinery, and a
  // never-written local would gain a poison driver it does not have today.
  // Recurses through generate blocks — the symbol is typically a genblock local
  // (`begin : active_lane`), which `scope.members()` alone never reaches.
  {
    std::function<void(const slang::ast::Scope&)> hoist_muts = [&](const slang::ast::Scope& sc) {
      for (const auto& member : sc.members()) {
        // Mirror pass 1's prefix bookkeeping EXACTLY: lname_of() memoizes the
        // flattened name the FIRST time it is asked, off `genblk_prefix_`, so
        // naming a genblock local from an empty prefix here would rename it
        // (`gen_num_lanes_0_active_lane_local_operands` -> `local_operands`)
        // for the whole module.
        if (member.kind == SymbolKind::GenerateBlock) {
          const auto& gen = member.as<slang::ast::GenerateBlockSymbol>();
          if (gen.isUninstantiated) {
            continue;
          }
          auto saved_prefix = genblk_prefix_;
          if (!gen.name.empty() || gen.getParentScope()->asSymbol().kind != SymbolKind::GenerateBlockArray) {
            genblk_prefix_ = absl::StrCat(genblk_prefix_, gen.getExternalName(), "_");
          }
          hoist_muts(gen);
          genblk_prefix_ = saved_prefix;
          continue;
        }
        if (member.kind == SymbolKind::GenerateBlockArray) {
          const auto& arr = member.as<slang::ast::GenerateBlockArraySymbol>();
          auto saved_prefix = genblk_prefix_;
          for (const auto* entry : arr.entries) {
            std::string idx_txt = entry->arrayIndex != nullptr ? entry->arrayIndex->toString() : std::to_string(entry->constructIndex);
            genblk_prefix_ = absl::StrCat(saved_prefix, arr.getExternalName(), "_", idx_txt, "_");
            hoist_muts(*entry);
          }
          genblk_prefix_ = saved_prefix;
          continue;
        }
        if (member.kind != SymbolKind::Variable) {
          continue;  // a Net's driver is a ContinuousAssign — never inside an arm
        }
        const auto& vsym = member.as<slang::ast::ValueSymbol>();
        if (declared_.contains(&vsym) || reg_syms_.contains(&vsym) || wire_syms_.contains(&vsym) || wire_split_tmp_.contains(&vsym)
            || input_syms_.contains(&vsym) || output_syms_.contains(&vsym)) {
          continue;
        }
        if (!is_plain_scalar_net(vsym)) {
          continue;  // structs / memories / flattened buses have their own pre-declare
        }
        if (!writers_of.contains(&vsym) && !undriven_init_.contains(&vsym)) {
          continue;  // never driven: leave the (already undriven) read path alone
        }
        declare_value_symbol(vsym, /*force_reg=*/false);
      }
    };
    hoist_muts(scope);
  }
  // ── hoist plain module-level combinational variables ──────────────────────

  // ── a WIRE-classified OUTPUT port needs its buffer too ─────────────────────
  // An output port is declared from io_meta, so `declared_` already holds it
  // and the lazy declare_value_symbol path never fires; the poison loop below
  // then deliberately skips it (a wire is single-driver, a poison would be a
  // second driver). Net effect today: the name binds NOTHING, so a read the
  // dataflow sort placed ahead of the driver resolves to nil — prim_mul_div's
  // `req_ready`, txfma_e2's `exp_res_2f3_f2a_h`, vpu_lane_tima's `tima_out_o`.
  // Emit the same `wire` declare every other cyclic net gets: tolg binds the
  // name to a passthrough buffer, stores route to its din, and build() wires
  // the buffer output to the graph output sink. Deterministic order.
  {
    std::vector<const slang::ast::Symbol*> wouts;
    for (const auto* sym : output_syms_) {
      if (!wire_syms_.contains(sym) || reg_syms_.contains(sym) || !sym_lname_.contains(sym) || packed_wire_bits_.contains(sym)) {
        continue;
      }
      const auto* vs = sym->as_if<slang::ast::ValueSymbol>();
      if (vs == nullptr || wire_split_tmp_.contains(sym) || release_wires_.contains(sym)) {
        continue;
      }
      // Scalars only: an aggregate output rides the bundle/shadow machinery. An escaped name (`\p.e3`, a tuple leaf
      // a netlist writer flattened) is still one scalar net here and needs the buffer like any other: without it a
      // cell that reads the port ahead of the flop driving it read nil (lhdtrack br_flow_xbar_rr, native lec).
      if (!is_plain_scalar_net(*vs)) {
        continue;
      }
      wouts.push_back(sym);
    }
    std::sort(wouts.begin(), wouts.end(), sym_emit_less);
    for (const auto* sym : wouts) {
      auto ti = tinfo(sym->as<slang::ast::ValueSymbol>().getType());
      set_pending_loc(sym->location);
      builder_.create_declare_stmts(sym_lname_.at(sym), "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
      clear_pending_loc();
    }
  }

  // X-default poison-init for every COMBINATIONAL (non-reg) output: emit
  // `out = 0b?` before any driver. A legal Verilog output the body
  // never drives defaults to X — this makes that explicit (Pyrope would
  // otherwise reject an undriven output). A real driver supersedes it (the
  // coalescer DSE-drops it, or a conditional drive folds it to the mux ELSE arm
  // = correct X-when-not-selected). This is what lets tolg drop its
  // is_verilog_origin undriven-output leniency and keep the hard error for a
  // genuinely-undriven PYROPE output. Output regs already have a q-pin driver,
  // so they are excluded (a poison-init would double-drive) — and so is a
  // WIRE-classified output (a wire is single-driver; the poison store would be
  // a second driver, and a SPLIT wire's accumulator already carries the poison
  // as its declare init). Deterministic order.
  {
    std::vector<const slang::ast::Symbol*> couts;
    for (const auto* sym : output_syms_) {
      if (reg_syms_.contains(sym) || !output_info_.contains(sym) || !sym_lname_.contains(sym) || wire_syms_.contains(sym)) {
        continue;
      }
      // Skip an ESCAPED (`\`-quoted, i.e. dotted) output name — that is a
      // struct/tuple LEAF (`p.q`), driven through a shadow-mut that already
      // X-fills its undriven leaves. A whole-output poison here fights that
      // machinery and re-emits as a malformed nested-backtick name. Only plain
      // SCALAR outputs (which the body drives — or not — as a whole) get poison.
      const auto& ln = sym_lname_.at(sym);
      if (!ln.empty() && ln.front() == '`') {
        continue;
      }
      couts.push_back(sym);
    }
    std::sort(couts.begin(), couts.end(), sym_emit_less);
    for (const auto* sym : couts) {
      set_pending_loc(sym->location);
      // The port type supplies the width, including wide signed outputs.
      builder_.create_assign_stmts(sym_lname_.at(sym), "0b?");
      clear_pending_loc();
    }
    // M7: every COMB bundle OUTPUT port drives a local per-field SHADOW
    // accumulator (`<port>__bpo.<field>` mut leaves, poison-initialized like
    // the flat-path outputs); the port leaves themselves get exactly ONE
    // top-level store each — the end-of-module bridge below. This keeps the
    // RECOMPILE of the emitted Pyrope on the safe side of upass.ssa's
    // port-tuple flatten (>=2 top-level stores to an output tuple leaf make
    // the version commit clobber every if-arm store — writeback_unit's
    // l2_req_data_o refuted as constant 0). Reg-driven bundle ports were
    // re-routed at declare_reg (their own single-store bridge), so they are
    // no longer in bundle_port_info_ here.
    std::vector<const slang::ast::Symbol*> bouts;
    for (const auto& [sym, si] : bundle_port_info_) {
      if (!output_syms_.contains(sym) || reg_syms_.contains(sym) || !sym_lname_.contains(sym)) {
        continue;
      }
      bouts.push_back(sym);
    }
    std::sort(bouts.begin(), bouts.end(), sym_emit_less);
    for (const auto* sym : bouts) {
      const auto fields = bundle_port_info_.at(sym).fields;  // copy (builder can rehash)
      std::string stem = sym_lname_.at(sym);
      if (!stem.empty() && stem.front() == '`') {
        stem = stem.substr(1, stem.size() - 2);
      }
      std::string shadow = unique_suffixed(stem, "__bpo");
      std::string resolved = unique_suffixed(stem, "__bpr");
      set_pending_loc(sym->location);
      for (const auto& f : fields) {
        builder_.create_declare_stmts(absl::StrCat(resolved, ".", f.name), "wire", int_max_str(f.bits, f.is_signed), int_min_str(f.bits, f.is_signed));
        auto leaf = absl::StrCat(shadow, ".", f.name);
        builder_.create_declare_stmts(leaf, "mut", "", "");
        if (f.is_signed) {
          builder_.create_assign_stmts(leaf, "0sb?");
        } else {
          std::string qmarks(static_cast<size_t>(f.bits > 0 ? f.bits : 1), '?');
          builder_.create_assign_stmts(leaf, absl::StrCat("0ub", qmarks));
        }
      }
      clear_pending_loc();
      bundle_out_shadow_.emplace(sym, std::move(shadow));
      bundle_out_resolved_.emplace(sym, std::move(resolved));
    }
  }

  // ── pass 4: emit ──────────────────────────────────────────────────────────
  // Cyclic drivers emit last (after the topologically-ordered ones); their nets
  // are declared `wire`, so a forward read binds to the resolved net.
  //
  // Split wires (multiply-written): pre-declare `mut <tmp>` (poison) + `wire
  // <net>` (real width) up front, before any driver — the wire is
  // position-independent so an early read binds to its later bridge driver.
  // wire_split_tmp_ is pointer-keyed; this loop appends IR, so linearize it.
  for (const auto* wsym : emit_ordered(wire_split_tmp_)) {
    const std::string& tmp = wire_split_tmp_.at(wsym);
    const auto* vs = wsym->as_if<slang::ast::ValueSymbol>();
    if (vs == nullptr || split_state_.contains(wsym)) {
      continue;  // declared and seeded by declare_reg
    }
    // A FLATTENED-AGGREGATE split: the mut accumulator is the ALREADY-declared
    // flat bus — declare only the reader-side wire, at the bus's flat width.
    if (wire_split_flat_.contains(wsym)) {
      set_pending_loc(vs->location);
      if (auto mit = mem_info_.find(vs); mit != mem_info_.end()) {
        const int flat_bits = mit->second.elem_bits * static_cast<int>(mit->second.size);
        builder_.create_declare_stmts(lname_of(*vs), "wire", int_max_str(flat_bits, false), int_min_str(flat_bits, false));
      } else {
        const auto ti = tinfo(vs->getType());
        builder_.create_declare_stmts(lname_of(*vs), "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
      }
      clear_pending_loc();
      continue;
    }
    auto ti = tinfo(vs->getType());
    auto foo = lname_of(*vs);
    set_pending_loc(vs->location);
    // Poison rides the declare's INIT child (`mut tmp = 0ub?…`), NOT a separate
    // store: the accumulator is written far from its declare (a later driver's
    // mux), so a separate poison store would survive the writer's mux-fold and
    // read back as a SECOND `mut tmp = …` (redeclaration). As a declare init it
    // is rendered once by write_declare, which marks the name declared so the
    // accumulating writes reassign without a `mut` prefix.
    builder_.create_declare_stmts(tmp, "mut", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed), "0b?");
    builder_.create_declare_stmts(foo, "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
    clear_pending_loc();
    declared_.insert(wsym);  // suppress the lazy wire declare
  }

  absl::flat_hash_set<const slang::ast::ValueSymbol*> no_settled_form;
  for (size_t i = 0; i < drivers.size(); ++i) {
    for (const auto& [net, bits] : late[i]) {
      if ((!wire_split_tmp_.contains(net) && !struct_split_tmp_.contains(net) && !bundle_out_resolved_.contains(net)) || is_tracked(*net)) {
        if (no_settled_form.insert(net).second) {
          emit_unsupported(slang::SourceRange(drivers[i].member->location, drivers[i].member->location), "unsupported-driver-order",
                           absl::StrCat("--reader slang cannot order the partial drivers of '", net->name,
                                        "': one of them reads bits that a later one writes, and the variable has no form that gives it their final value"),
                           "give the bits that each of them writes a net of their own, or write every bit before the driver that reads it");
        }
      }
    }
  }

  auto emit_driver = [&](size_t i) {
    const auto& d = drivers[i];
    auto saved_prefix = genblk_prefix_;
    genblk_prefix_ = d.prefix;
    bundle_proc_writes_.clear();
    if (d.member->kind == SymbolKind::ProceduralBlock) {
      for (const auto* w : d.writes) {
        bundle_proc_writes_.insert(w);
      }
    }
    // Re-arm the unroll budget per DRIVER, not per process. A `for` loop can
    // also reach the lowerer from a continuous assign or a net initializer —
    // through an inlined `function automatic` body, which is how bedrock's
    // br_lfsr spells its state advance — and those never enter lower_process,
    // so a budget armed only there is still 0 and `unroll_tick` fails the very
    // first iteration ("loop unroll limit of 4000 exhausted" on `for (int i =
    // 0; i < 1; i++)`).
    unroll_budget_ = options_.unroll_limit;
    // A split continuous equation reads the RESOLVED wire, not the accumulator
    // that receives its own partial store. Lower its RHS before redirecting the
    // written symbol to `__wtmp`; this makes sibling slice drivers concurrent
    // instead of snapshotting poison in source order.
    std::optional<std::string> resolved_cont_rhs;
    if (d.member != nullptr && d.member->kind == SymbolKind::ContinuousAssign) {
      for (const auto* w : d.writes) {
        if ((resolved_cont_selfrefs.contains(w) || struct_split_tmp_.contains(w)) && d.rhs_reads.contains(w)) {
          const auto& raw = d.member->as<slang::ast::ContinuousAssignSymbol>().getAssignment();
          if (raw.kind == ExpressionKind::Assignment) {
            // Install the continuous-assign context lower_continuous_assign
            // would install: this runs BEFORE it, so the PREVIOUS driver's
            // procedural state (proc_blocking_written_ gates the lazy declare
            // in lower_named_value) would otherwise still be in effect, and
            // the pending loc would be empty so the RHS statements would carry
            // no source mapping.
            proc_kind_ = Proc_kind::none;
            proc_assign_style_.clear();
            proc_blocking_written_.clear();
            current_assign_nonblocking_ = false;
            set_pending_loc(raw.sourceRange);
            resolved_cont_rhs = to_int_value(lower_rvalue(raw.as<slang::ast::AssignmentExpression>().right()));
            clear_pending_loc();
          }
          break;
        }
      }
    }
    // Split-wire redirect: while THIS driver (a writer of the net) emits, its
    // writes AND its own RMW reads resolve to the `mut` accumulator; every other
    // driver keeps reading the resolved wire.
    std::vector<std::pair<const slang::ast::Symbol*, std::string>> restore;
    std::vector<std::pair<const slang::ast::Symbol*, std::string>> own_writes;  // and the accumulator they go to
    cur_proc_ = d.member->kind == SymbolKind::ProceduralBlock ? &d.member->as<slang::ast::ProceduralBlockSymbol>() : nullptr;
    if (!wire_split_tmp_.empty()) {
      for (const auto* w : d.writes) {
        auto it = wire_split_tmp_.find(w);
        if (it != wire_split_tmp_.end()) {
          if (writes_state(*w)) {
            continue;  // reads the resolved composite and writes its register
          }
          restore.emplace_back(w, sym_lname_[w]);
          sym_lname_[w] = it->second;
          if (cur_proc_ != nullptr && cur_proc_->procedureKind != slang::ast::ProceduralBlockKind::Initial && split_state_.contains(w)) {
            own_writes.emplace_back(w, start_own_writes(w->as<slang::ast::ValueSymbol>()));
          }
        }
      }
    }
    for (const auto* w : d.writes) {
      if (auto it = struct_split_tmp_.find(w); it != struct_split_tmp_.end()) {
        restore.emplace_back(w, sym_lname_[w]);
        sym_lname_[w] = it->second;
      }
    }
    if (d.member->kind == SymbolKind::ProceduralBlock) {
      redirect_drive_writes(d.writes, restore);
    }
    for (const auto& [net, bits] : late[i]) {
      Late_bits entry{.bits = bits, .own = {}, .net = {}, .leaves = !wire_split_tmp_.contains(net)};
      if (cur_proc_ != nullptr) {
        entry.own = drive_bits(*d.member, *net).written();
      }
      if (const auto it = std::ranges::find(restore, net, &std::pair<const slang::ast::Symbol*, std::string>::first); it != restore.end()) {
        entry.net = it->second;
      } else if (const auto bundle = bundle_out_resolved_.find(net); bundle != bundle_out_resolved_.end()) {
        entry.net = bundle->second;
      } else {
        continue;  // refused above
      }
      late_bits_.emplace(net, std::move(entry));
    }
    split_redirects_ = &restore;
    switch (d.member->kind) {
      case SymbolKind::Net: {
        const auto& ns = d.member->as<slang::ast::NetSymbol>();
        proc_kind_ = Proc_kind::none;
        set_pending_loc(ns.getInitializer()->sourceRange);
        if (!declared_.contains(&ns) && !input_syms_.contains(&ns)) {
          declare_value_symbol(ns, false);
        }
        if (write_released_init(ns)) {
          clear_pending_loc();
          break;
        }
        // A scalar-struct-var net declares per-field leaves and ALL its reads
        // (whole or by-field) go through those leaves, but the whole-net initializer
        // never wrote them -> reads resolve to nil (collect_struct_pattern_assigns
        // only scans ContinuousAssign, missing the initializer form). Split the
        // initializer into per-field writes like the continuous-`assign x = '{...}`
        // path — ALWAYS when the var is bundle-declared: an old narrower gate
        // (all-scalar or read-by-field) left a NESTED struct that is read only
        // WHOLE on the flat-store path, but a whole read of a scalar-struct-var
        // ALSO resolves through the leaves, so that flat store was a dual
        // identity the reads never saw (CtrlBlock's
        // `_GEN_3923 = '{...cfVec[7].bits...}` consumed by a whole-concat:
        // decl-only `= nil` in the emitted Pyrope -> "incompletely driven").
        // Nested fields are flattened scalar leaves since the Type-B bundle
        // work, so leaf<->whole round-trips cleanly for them too.
        const auto use = struct_use_of(ns);
        if (const char* dbg = livehd::debug::env<"LHD_SLANG_DUMP_NETINIT">(); dbg != nullptr && ns.name.find(dbg) != std::string_view::npos) {
          std::fprintf(stderr,
                       "[SLANG_NETINIT] '%s' scalar_struct=%d all_scalar=%d field_read=%d deep_access=%d "
                       "whole_copied=%d deep_written=%d\n",
                       std::string(ns.name).c_str(), is_scalar_struct_var(ns) ? 1 : 0, struct_is_all_scalar(ns) ? 1 : 0, use.field_read ? 1 : 0,
                       use.deep_accessed ? 1 : 0, use.whole_copied ? 1 : 0, use.deep_written ? 1 : 0);
        }
        if (is_scalar_struct_var(ns) && (livehd::debug::env<"LHD_SLANG_NETINIT_OLDGATE">() == nullptr || struct_is_all_scalar(ns) || use.field_read)) {
          current_assign_nonblocking_ = false;
          if (assign_struct_whole(ns, *ns.getInitializer())) {
            clear_pending_loc();
            break;
          }
        }
        // A net is an integer lvalue, so a bool initializer (e.g. `wire x =
        // a == b;`) materializes to 0/1 — the same rule lower_assign applies to
        // the continuous-`assign` path.
        auto v = to_int_value(lower_rvalue(*ns.getInitializer()));
        builder_.create_assign_stmts(lname_of(ns), v);
        clear_pending_loc();
        break;
      }
      case SymbolKind::PrimitiveInstance: {
        const auto& primitive = d.member->as<slang::ast::PrimitiveInstanceSymbol>();
        const auto name = primitive.primitiveType.name;
        const auto ports = primitive.getPortConnections();
        const size_t outputs = slang_release::gate_outputs(primitive).value_or(0);
        proc_kind_ = Proc_kind::none;
        proc_assign_style_.clear();
        proc_blocking_written_.clear();
        current_assign_nonblocking_ = false;
        set_pending_loc(primitive.location);
        if (primitive.getDelay() != nullptr) {
          emit_warning(slang::SourceRange(primitive.location, primitive.location), "delay-ignored", "unsupported",
                       "primitive delay is ignored (synthesis semantics)");
        }
        if (lower_release_gate(primitive)) {
          clear_pending_loc();
          break;
        }
        // A gate reads the settled value of its inputs, also of a net it drives another bit of.
        for (auto& [w, resolved] : restore) {
          std::swap(sym_lname_[w], resolved);
        }
        auto value = to_int_value(lower_rvalue(*ports[outputs]));
        for (size_t port_index = outputs + 1; port_index < ports.size(); ++port_index) {
          auto input = to_int_value(lower_rvalue(*ports[port_index]));
          if (name == "and" || name == "nand") {
            value = builder_.create_bit_and_stmts(value, input);
          } else if (name == "or" || name == "nor") {
            value = builder_.create_bit_or_stmts({value, input});
          } else {
            value = builder_.create_bit_xor_stmts(value, input);
          }
        }
        if (name == "not" || name == "nand" || name == "nor" || name == "xnor") {
          value = builder_.create_bit_not_stmts(value);
        }
        // Built-in gate terminals are scalar; array instances have already
        // been sliced into their individual connections by slang.
        value = fit_wrap(value, 1, false);
        for (auto& [w, accumulator] : restore) {
          std::swap(sym_lname_[w], accumulator);
        }
        for (size_t port_index = 0; port_index < outputs; ++port_index) {
          write_gate(primitive, *ports[port_index], value);
        }
        clear_pending_loc();
        break;
      }
      case SymbolKind::ContinuousAssign:
        lower_continuous_assign(d.member->as<slang::ast::ContinuousAssignSymbol>(), resolved_cont_rhs ? &*resolved_cont_rhs : nullptr);
        break;
      case SymbolKind::ProceduralBlock  : lower_process(d.member->as<slang::ast::ProceduralBlockSymbol>()); break;
      case SymbolKind::Instance         : lower_instance(d.member->as<slang::ast::InstanceSymbol>()); break;
      case SymbolKind::UninstantiatedDef: lower_unknown_instance(d.member->as<slang::ast::UninstantiatedDefSymbol>(), d.bb_outs); break;
      default                           : break;
    }
    late_bits_.clear();
    for (const auto& [w, accumulator] : own_writes) {
      const auto& vs = w->as<slang::ast::ValueSymbol>();
      const auto ti = tinfo(vs.getType());
      const auto value = to_pattern(lname_of(vs), ti.bits, ti.is_signed);
      for (const auto& [lo, hi] : drive_bits(*cur_proc_, vs).written().at) {
        builder_.create_set_mask_stmts(accumulator, extract_field(value, lo, static_cast<int>(hi - lo)), std::to_string(lo), std::to_string(hi));
      }
    }
    genblk_prefix_ = saved_prefix;
    split_redirects_ = nullptr;
    bundle_proc_writes_.clear();
    cur_proc_ = nullptr;
    for (auto& [w, name] : restore) {
      sym_lname_[w] = name;  // → back to the resolved wire for other drivers
    }
  };

  for (size_t i : order) {
    emit_driver(i);
  }
  for (size_t i : cyclic) {
    emit_driver(i);
  }

  resolve_release_nets();

  // Assemble each vector once. All early whole/dynamic reads bind to this
  // wire; constant bit/slice reads bind directly to the scalar wires above.
  for (const auto* sym : emit_ordered(packed_wire_bits_)) {
    const auto& bits = packed_wire_bits_.at(sym);
    std::vector<Lnast_builder::Concat_lane> lanes;
    for (auto it = bits.rbegin(); it != bits.rend(); ++it) {
      lanes.push_back({*it, 1});
    }
    const auto& vs = sym->as<slang::ast::ValueSymbol>();
    const auto ti = tinfo(vs.getType());
    set_pending_loc(vs.location);
    auto packed = builder_.create_concat_stmts(lanes);
    builder_.create_assign_stmts(lname_of(vs), fit_wrap(packed, ti.bits, ti.is_signed));
    clear_pending_loc();
  }

  // Split-wire bridges: the single driver of each split wire, `<net> =
  // <net>__wtmp`, emitted after every write to the accumulator has landed.
  for (const auto* wsym : emit_ordered(wire_split_tmp_)) {
    const auto* vs = wsym->as_if<slang::ast::ValueSymbol>();
    if (vs == nullptr) {
      continue;
    }
    set_pending_loc(vs->location);
    const auto& accumulator = wire_split_tmp_.at(wsym);
    const auto ti = tinfo(vs->getType());
    builder_.create_assign_stmts(lname_of(*vs), split_state_.contains(wsym) && ti.is_signed ? fit_wrap(accumulator, ti.bits, true) : accumulator);
    clear_pending_loc();
  }

  for (const auto* sym : emit_ordered(struct_split_tmp_)) {
    const auto fields = struct_var_info_.at(sym).fields;
    const auto resolved = lname_of(*sym);
    const auto accumulator = struct_split_tmp_.at(sym);
    for (const auto& f : fields) {
      emit_leaf_store(absl::StrCat(resolved, ".", f.name), read_leaf(absl::StrCat(accumulator, ".", f.name)));
    }
  }

  // M7 bundle-output bridges: `port.field = <shadow>.field`, ONE top-level
  // store per port leaf, after every body driver has written the shadow.
  // Deterministic order (pointer-keyed map iteration varies run-to-run).
  {
    std::vector<const slang::ast::Symbol*> bports;
    for (const auto& [sym, shadow] : bundle_out_shadow_) {
      bports.push_back(sym);
    }
    std::sort(bports.begin(), bports.end(), sym_emit_less);
    for (const auto* sym : bports) {
      auto it = bundle_port_info_.find(sym);
      if (it == bundle_port_info_.end() || !sym_lname_.contains(sym)) {
        continue;
      }
      const auto fields = it->second.fields;  // copy (builder can rehash)
      const auto shadow = bundle_out_shadow_.at(sym);
      const auto base = sym_lname_.at(sym);
      set_pending_loc(sym->location);
      for (const auto& f : fields) {
        auto v = read_leaf(absl::StrCat(shadow, ".", f.name));
        emit_leaf_store(absl::StrCat(bundle_out_resolved_.at(sym), ".", f.name), v);
        emit_leaf_store(absl::StrCat(base, ".", f.name), v);
      }
      clear_pending_loc();
    }
  }
}

// A combinational process writes some bits of a variable whose other bits hold state. Its writes go to a value of their own
// until it ends: a mux of the whole variable would make these bits depend on the state. Returns the accumulator.
std::string Slang_context::start_own_writes(const slang::ast::ValueSymbol& sym) {
  const auto accumulator = lname_of(sym);
  const auto ti = tinfo(sym.getType());
  const auto& own = drive_bits(*cur_proc_, sym);
  auto before = own.written();  // it may leave these as they are
  before.remove(own.always);
  before.add(own.reads);
  before.add(own.scans);
  std::vector<Placed_bits> pieces;
  for (const auto& [lo, hi] : before.at) {
    pieces.push_back({lo, hi, extract_field(to_pattern(accumulator, ti.bits, ti.is_signed), lo, static_cast<int>(hi - lo))});
  }
  const auto name = suffixed_ref_of(accumulator, "__own");
  const auto start
      = join_bits(std::move(pieces), ti.bits, [](int64_t lo, int64_t hi) { return absl::StrCat("0ub", std::string(static_cast<size_t>(hi - lo), '?')); });
  builder_.create_declare_stmts(name, "mut", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
  builder_.create_assign_stmts(name, ti.is_signed ? fit_wrap(start, ti.bits, true) : start);
  sym_lname_[&sym] = name;
  return accumulator;
}

// The bits of `sym` that more than one of `procs` writes.
const Slang_context::Bit_ranges& Slang_context::shared_bits(const slang::ast::ValueSymbol& sym,
                                                            const std::vector<const slang::ast::ProceduralBlockSymbol*>& procs) {
  const auto [it, fresh] = shared_bits_.try_emplace({&sym, procs.front()});
  if (fresh) {
    Bit_ranges seen;
    for (const auto* proc : procs) {
      const auto written = drive_bits(*proc, sym).written();
      auto again = written;
      again.keep(seen);
      it->second.add(again);
      seen.add(written);
    }
  }
  return it->second;
}

// Copy what this clocked process wrote with `=` to the register, but for the
// bits of the other processes that write it.
void Slang_context::commit_written_bits(const slang::ast::ValueSymbol& sym, const std::string& value) {
  const auto* part = state_part(sym);
  if (part == nullptr && writes_state(sym)) {
    return;  // every write is in an arm that never runs
  }
  const auto* source = &sym;
  for (const auto& [net, companion] : drive_sym_) {
    source = companion == &sym ? net : source;  // the drive of a variable is written where the variable is
  }
  const auto target = reg_net_of(sym);
  const auto writers = state_writers_.find(source);
  if (part == nullptr && (writers == state_writers_.end() || writers->second.size() < 2)) {
    if (packed_mem_regs_.contains(&sym)) {
      builder_.create_set_mask_stmts(target, value, "0", std::to_string(tinfo(sym.getType()).bits));  // a store gives it to each entry
    } else {
      builder_.create_assign_stmts(target, value);
    }
    return;
  }
  const auto& own = drive_bits(*cur_proc_, *source);
  auto written = own.written();
  auto unsure = written;  // it may have left these to another process
  unsure.keep(shared_bits(*source, part != nullptr ? part->procs : writers->second));
  unsure.remove(own.always);
  if (!unsure.empty() && !state_is_read(*source)) {
    unsure = {};
  }
  written.remove(unsure);
  const auto ti = tinfo(sym.getType());
  const auto bits = to_pattern(value, ti.bits, ti.is_signed);
  const int64_t first = part != nullptr ? part->lo : 0;
  const int64_t width = part != nullptr ? part->bits : ti.bits;
  for (const auto& [lo, hi] : written.at) {
    if (part == nullptr && hi - lo == width) {
      builder_.create_assign_stmts(target, value);
    } else if (hi - lo == width) {
      builder_.create_assign_stmts(target, extract_field(bits, lo, static_cast<int>(width)));
    } else {
      builder_.create_set_mask_stmts(target, extract_field(bits, lo, static_cast<int>(hi - lo)), std::to_string(lo - first), std::to_string(hi - first));
    }
  }
  if (unsure.empty()) {
    return;
  }
  // A bit that still has its old value needs no write, whoever left it alone.
  static constexpr int64_t kMaxUnsure = 4096;
  int64_t count = 0;
  for (const auto& [lo, hi] : unsure.at) {
    count += hi - lo;
  }
  if (count > kMaxUnsure) {
    emit_unsupported(sym.location, "multiple-writers", absl::StrCat("cannot tell which bits of '", sym.name, "' each of its processes writes"),
                     "use nonblocking assignments, or one process");
    return;
  }
  const auto old = to_pattern(lname_of(sym), ti.bits, ti.is_signed);
  for (const auto& [lo, hi] : unsure.at) {
    for (int64_t bit = lo; bit < hi; ++bit) {
      const auto now = extract_field(bits, bit, 1);
      const auto changed = mark_bool(builder_.create_ne_stmts(now, extract_field(old, bit, 1)));
      const auto branch = builder_.create_if_stmt(false);
      builder_.add_if_cond(branch, changed);
      builder_.push_stmts(builder_.add_if_stmts(branch));
      builder_.create_set_mask_stmts(target, now, std::to_string(bit - first), std::to_string(bit - first + 1));
      builder_.pop_stmts();
    }
  }
}

void Slang_context::lower_continuous_assign(const slang::ast::ContinuousAssignSymbol& ca, const std::string* precomputed_rhs) {
  proc_kind_ = Proc_kind::none;
  proc_assign_style_.clear();
  proc_blocking_written_.clear();
  proc_bit_reg_writes_.clear();
  proc_reset_regs_.clear();

  if (ca.getDelay() != nullptr) {
    emit_warning(slang::SourceRange(ca.location, ca.location), "delay-ignored", "unsupported", "assignment delay is ignored (synthesis semantics)");
  }

  const auto& as = ca.getAssignment();
  if (as.kind != ExpressionKind::Assignment) {
    emit_unsupported(ca.location, "unsupported-continuous-assign", "unsupported continuous assignment shape");
    return;
  }
  set_pending_loc(as.sourceRange);
  const auto& assign = as.as<slang::ast::AssignmentExpression>();
  if (write_released_assign(ca, assign, precomputed_rhs)) {
    // done
  } else if (precomputed_rhs != nullptr) {
    current_assign_nonblocking_ = false;
    assign_to(assign.left(), *precomputed_rhs);
  } else {
    lower_assign(assign);
  }
  clear_pending_loc();
}

// Canonical reset-name test (shared with pass/lec/query.cpp via str_tools;
// polarity is irrelevant here because a demoted reset is READ by the body, not
// wired to a reset pin).
static bool is_reset_like_name(std::string_view nm) { return str_tools::is_reset_like_name(nm); }

void Slang_context::lower_process(const slang::ast::ProceduralBlockSymbol& pbs) {
  if (plusarg_blocks_.contains(&pbs)) {
    return;
  }
  using slang::ast::ProceduralBlockKind;
  using slang::ast::TimingControlKind;

  proc_assign_style_.clear();
  proc_blocking_written_.clear();
  proc_bit_reg_writes_.clear();
  proc_reset_regs_.clear();
  unroll_budget_ = options_.unroll_limit;

  switch (pbs.procedureKind) {
    case ProceduralBlockKind::Initial: {
      struct Check : slang::ast::ASTVisitor<Check, slang::ast::VisitFlags::AllGood> {
        Slang_context& ctx;
        explicit Check(Slang_context& context) : ctx(context) {}
        void handle(const slang::ast::ConditionalStatement& branch) {
          if (const auto taken = ctx.const_cond_value(branch)) {
            if (*taken) {
              branch.ifTrue.visit(*this);
            } else if (branch.ifFalse) {
              branch.ifFalse->visit(*this);
            }
          } else {
            visitDefault(branch);
          }
        }
        void handle(const slang::ast::AssignmentExpression& assignment) {
          // A system task's output-argument wrapper is not a second initializer.
          if (assignment.right().kind == ExpressionKind::EmptyArgument) {
            return;
          }
          const auto* symbol = lhs_base_symbol(assignment.left());
          if (symbol && ctx.mem_init_images_.contains(symbol)) {
            ctx.emit_unsupported(assignment.sourceRange, "readmem-mixed-init", "file preload cannot be mixed with other initial assignments to the memory");
          }
          visitDefault(assignment);
        }
        void handle(const slang::ast::CallExpression& call) {
          const auto name = call.isSystemCall() ? call.getSubroutineName() : std::string_view{};
          if ((name == "$readmemh" || name == "$readmemb") && !ctx.readmem_calls_.contains(&call)) {
            ctx.emit_unsupported(call.sourceRange, "readmem-placement", "file preload must be an unconditional initial statement");
          }
          visitDefault(call);
        }
      } check(*this);
      pbs.getBody().visit(check);
      std::function<bool(const slang::ast::Statement&)> handled = [&](const slang::ast::Statement& stmt) {
        if (stmt.kind == StatementKind::Block) {
          return handled(stmt.as<slang::ast::BlockStatement>().body);
        }
        if (stmt.kind == StatementKind::Conditional) {
          const auto& branch = stmt.as<slang::ast::ConditionalStatement>();
          if (auto taken = const_cond_value(branch)) {
            return *taken ? handled(branch.ifTrue) : !branch.ifFalse || handled(*branch.ifFalse);
          }
        }
        if (stmt.kind == StatementKind::List) {
          for (const auto* child : stmt.as<slang::ast::StatementList>().list) {
            if (!handled(*child)) {
              return false;
            }
          }
          return true;
        }
        return stmt.kind == StatementKind::ExpressionStatement && readmem_calls_.contains(&stmt.as<slang::ast::ExpressionStatement>().expr);
      };
      // Constant scalar-register and memory-element initialization was
      // harvested before declarations. Other initial-block behavior remains
      // outside this synthesis reader: warn when the harvest dropped something,
      // or when it kept element writes that no memory consumes (a struct-element
      // memory, a packed array that stays a flat register, a bit of a vector),
      // and name the first such thing. A block the harvest kept entirely is
      // silent.
      std::string ignored;
      slang::SourceRange where(pbs.location, pbs.location);
      if (auto hit = initial_harvest_.find(&pbs); hit != initial_harvest_.end()) {
        ignored = hit->second.ignored;
        where = ignored.empty() ? where : hit->second.where;
        for (const auto* sym : hit->second.element_targets) {
          const auto& ct = sym->getType().getCanonicalType();
          // declare_unpacked keeps the contents of an unpacked array, and
          // reports a flattened PORT it cannot keep (`mem-init-ignored`); an
          // output nothing registers and a combinational array of structs have
          // no place for them. A packed 2-D
          // array keeps them as a memory, or whole as one flat value.
          const auto mit = mem_info_.find(sym);
          const bool kept = ct.kind == SymbolKind::FixedSizeUnpackedArrayType && !flat_array_syms_.contains(sym)
                                ? reg_syms_.contains(sym) || (!output_syms_.contains(sym) && (mit == mem_info_.end() || !mit->second.is_tuple))
                                : packed_mem_regs_.contains(sym) || flat_array_inits_.contains(sym);
          if (ignored.empty() && !kept) {
            ignored = absl::StrCat("the element writes to '", sym->name, "', which is not lowered as a memory");
            where = slang::SourceRange(sym->location, sym->location);
          }
        }
      } else if (!handled(pbs.getBody())) {
        ignored = "statements other than file preloads";  // a block the harvest did not walk
      }
      if (!ignored.empty()) {
        emit_warning(where, "initial-ignored", "unsupported",
                     absl::StrCat("only supported constant register/memory initialization is preserved; ignored: ", ignored));
      }
      return;
    }
    case ProceduralBlockKind::Final     : return;
    case ProceduralBlockKind::AlwaysComb: lower_comb_process(pbs.getBody()); return;
    case ProceduralBlockKind::AlwaysLatch:
      // The latch state vars were classified in collect_state_vars (declared as
      // mode "latch" → Ntype_op::Latch). The body lowers like any if/store; the
      // store rebinds the latch's din/enable shadows (tolg lower_if branch-merge
      // gives din = cond?d:q, enable = cond), exactly as for a reg.
      lower_comb_process(pbs.getBody());
      return;
    case ProceduralBlockKind::Always  :
    case ProceduralBlockKind::AlwaysFF: break;
  }

  const auto& stmt = pbs.getBody();
  // A standalone `assert/assume/cover property(...)` is modeled by slang as an
  // implicit Always procedural block whose body is the assertion (possibly
  // wrapped in a Block/List), NOT a Timed event-control. Assertions are not
  // synthesized, so ignore such bodies (mirrors lower_statement in slang_stmt.cpp).
  std::function<bool(const slang::ast::Statement&)> assertion_only = [&](const slang::ast::Statement& s) -> bool {
    switch (s.kind) {
      case StatementKind::Empty              :
      case StatementKind::ImmediateAssertion :
      case StatementKind::ConcurrentAssertion: return true;
      case StatementKind::Block              : return assertion_only(s.as<slang::ast::BlockStatement>().body);
      case StatementKind::List:
        for (const auto* c : s.as<slang::ast::StatementList>().list) {
          if (!assertion_only(*c)) {
            return false;
          }
        }
        return true;
      default: return false;
    }
  };
  if (stmt.kind != StatementKind::Timed && assertion_only(stmt)) {
    // NOT "ignore the block": walk it and lower every assertion we can. A
    // dropped `assume`/`restrict` leaves the environment unconstrained, so a
    // TRUE property comes back with a counterexample that cannot occur; a
    // dropped `assert property` proves nothing while exiting 0. Whatever cannot
    // be lowered is refused loudly below.
    std::function<void(const slang::ast::Statement&)> lower_assertions = [&](const slang::ast::Statement& s) {
      switch (s.kind) {
        case StatementKind::Empty: return;
        case StatementKind::ImmediateAssertion:
          if (!options_.ignore_assertions) {
            lower_immediate_assertion(s.as<slang::ast::ImmediateAssertionStatement>());
          }
          return;
        case StatementKind::ConcurrentAssertion:
          if (options_.ignore_assertions) {
            return;
          }
          if (!lower_concurrent_assertion(s.as<slang::ast::ConcurrentAssertionStatement>())) {
            emit_unsupported(s.sourceRange, "unsupported-property",
                             "a temporal SVA property (|->, |=>, ##N, [*n], sequences) is not supported by "
                             "--reader slang yet");
          }
          return;
        case StatementKind::Block: lower_assertions(s.as<slang::ast::BlockStatement>().body); return;
        case StatementKind::List:
          for (const auto* c : s.as<slang::ast::StatementList>().list) {
            lower_assertions(*c);
          }
          return;
        default: return;
      }
    };
    lower_assertions(stmt);
    return;
  }
  if (stmt.kind != StatementKind::Timed) {
    emit_unsupported(stmt.sourceRange, "unsupported-always", "always block without an event control is not supported by --reader slang");
    return;
  }
  const auto& timed = stmt.as<slang::ast::TimedStatement>();

  std::vector<const slang::ast::SignalEventControl*> edges;
  bool implicit = false;
  bool bad = false;

  std::function<void(const slang::ast::TimingControl&)> classify = [&](const slang::ast::TimingControl& tc) {
    switch (tc.kind) {
      case TimingControlKind::ImplicitEvent: implicit = true; break;
      case TimingControlKind::SignalEvent  : {
        const auto& se = tc.as<slang::ast::SignalEventControl>();
        if (se.iffCondition != nullptr) {
          emit_unsupported(tc.sourceRange, "unsupported-iff", "iff event qualifiers are not supported");
          bad = true;
          return;
        }
        switch (se.edge) {
          case slang::ast::EdgeKind::None   : implicit = true; break;  // @(a or b) sensitivity-list style
          case slang::ast::EdgeKind::PosEdge:
          case slang::ast::EdgeKind::NegEdge: edges.push_back(&se); break;
          case slang::ast::EdgeKind::BothEdges:
            emit_unsupported(tc.sourceRange, "unsupported-dual-edge", "dual-edge @(edge x) is not supported");
            bad = true;
            break;
        }
        break;
      }
      case TimingControlKind::EventList:
        for (const auto* ev : tc.as<slang::ast::EventListControl>().events) {
          classify(*ev);
        }
        break;
      default: emit_unsupported(tc.sourceRange, "unsupported-timing", "this event control is not supported by --reader slang"); bad = true;
    }
  };
  classify(timed.timing);

  if (bad) {
    return;
  }
  if (implicit && !edges.empty()) {
    emit_unsupported(timed.timing.sourceRange, "edge-implicit-mixing", "mixing edge and non-edge sensitivity in one always block is not supported");
    return;
  }
  if (implicit || edges.empty()) {
    lower_comb_process(timed.stmt);
    return;
  }

  // Edge-sensitive: extract the async-reset rungs (yosys-slang
  // interpret_async_pattern) until one clock trigger remains. Each extra
  // edge trigger must guard the next if/else rung; its then-arm holds the
  // CONST reset values, which become per-reg initial/reset_pin/sync attrs.
  std::vector<const slang::ast::Statement*> prologue;
  const slang::ast::Statement* body = &timed.stmt;
  bool peeled_any = false;  // a rung already extracted?
  std::vector<std::string> inactive_async_guards;

  // A constant bit-select is a plain one-bit event signal too. cgen uses this
  // form when a boolean reset cone retains harmless width headroom, emitting
  // the same `net[0]` in the event control and guard. Keep the selected bit in
  // the identity so `posedge bus[0]` cannot accidentally match `if (bus[1])`.
  struct Plain_event_signal {
    const slang::ast::ValueSymbol* sym = nullptr;
    std::optional<int64_t> bit;
    std::vector<const slang::ast::Symbol*> fields;
  };
  auto plain_event_signal = [&](const slang::ast::Expression& raw) -> std::optional<Plain_event_signal> {
    const slang::ast::Expression* e = &raw;
    while (e->kind == ExpressionKind::Conversion) {
      e = &e->as<slang::ast::ConversionExpression>().operand();
    }
    Plain_event_signal signal;
    if (e->kind == ExpressionKind::ElementSelect) {
      const auto& sel = e->as<slang::ast::ElementSelectExpression>();
      signal.bit = try_eval_int(sel.selector());
      if (!signal.bit) {
        return std::nullopt;
      }
      e = &sel.value();
    }
    while (e->kind == ExpressionKind::Conversion || e->kind == ExpressionKind::MemberAccess) {
      if (e->kind == ExpressionKind::Conversion) {
        e = &e->as<slang::ast::ConversionExpression>().operand();
        continue;
      }
      const auto& field = e->as<slang::ast::MemberAccessExpression>();
      signal.fields.push_back(&field.member);
      e = &field.value();
    }
    // An edge on a vector observes its low bit. A truth test on a vector
    // member cannot be represented by binding the field as a scalar reset.
    if (!signal.fields.empty() && !signal.bit && raw.type->getBitWidth() != 1) {
      return std::nullopt;
    }
    if (e->kind != ExpressionKind::NamedValue) {
      return std::nullopt;
    }
    signal.sym = &e->as<slang::ast::NamedValueExpression>().symbol;
    return signal;
  };

  // Fallback when a rung cannot be extracted (compound guard `if (rst || soft)`,
  // missing else arm, non-const async load, ...): LEC and lhd sim observe state
  // only AFTER a clock update, so an edge-triggered reset is indistinguishable
  // from a synchronous one — drop the reset's edge trigger and lower the body as
  // ordinary clocked logic that READS the signal (yosys async2sync semantics).
  //
  // This is sound ONLY under three gates (each guards a confirmed miscompile):
  //  (1) NO rung has peeled yet. A peeled reset is no longer present in the
  //      residual body, so lowering that body synchronously would drop it — a reg
  //      reset by the peeled rung but written in the residual body would update
  //      while the async reset is held high at a clock edge.
  //  (2) every demoted signal is READABLE here (module input or module-level /
  //      generate net). A non-readable reset lowers to a driverless poison-init
  //      whose guard folds to a constant, silently killing the reset arm.
  //  (3) every demoted signal is actually REFERENCED in the residual body, so the
  //      synchronous lowering re-derives the reset AND the surviving edge is
  //      genuinely the clock. This refuses a reset-token-named CLOCK (`clk_por`):
  //      the clock is not read as data in the body, so demoting it (which would
  //      move the flop onto the guard signal's domain) is rejected.
  // Only reset-named triggers demote (an unrecognized second edge stays a hard
  // error), and exactly one trigger — the clock — must remain.
  auto demote_reset_edges = [&]() -> bool {
    if (peeled_any) {
      return false;  // gate (1)
    }
    std::vector<size_t> demote;
    for (size_t i = 0; i < edges.size(); ++i) {
      if (edges[i]->expr.kind == ExpressionKind::NamedValue && is_reset_like_name(edges[i]->expr.as<slang::ast::NamedValueExpression>().symbol.name)) {
        demote.push_back(i);
      }
    }
    if (demote.empty() || edges.size() - demote.size() != 1) {
      return false;  // need exactly one surviving edge (the clock)
    }

    Named_value_collector body_reads;
    body->visit(body_reads);
    absl::flat_hash_set<const slang::ast::ValueSymbol*> read_set(body_reads.syms.begin(), body_reads.syms.end());

    auto is_readable = [&](const slang::ast::ValueSymbol* sym) { return input_syms_.contains(sym) || is_module_level(*sym); };
    for (size_t idx : demote) {
      const auto* sym = &edges[idx]->expr.as<slang::ast::NamedValueExpression>().symbol;
      if (!is_readable(sym) || !read_set.contains(sym)) {
        return false;  // gates (2) + (3)
      }
    }
    // A demoted module-level net (not an input) must be declared so the
    // synchronous body can read its driver.
    for (size_t idx : demote) {
      const auto* sym = &edges[idx]->expr.as<slang::ast::NamedValueExpression>().symbol;
      if (!input_syms_.contains(sym) && !declared_.contains(sym)) {
        declare_value_symbol(*sym, /*force_reg=*/false);
      }
    }
    for (auto it = demote.rbegin(); it != demote.rend(); ++it) {
      const auto& sym = edges[*it]->expr.as<slang::ast::NamedValueExpression>().symbol;
      emit_warning(edges[*it]->sourceRange, "async-reset-as-sync", "time",
                   std::string("edge-triggered reset '") + std::string(sym.name)
                       + "' has no extractable async-reset rung; modeled as a synchronous reset (state is only observed after clock updates)");
      edges.erase(edges.begin() + static_cast<std::ptrdiff_t>(*it));
    }
    return true;
  };

  // Registers that already took an async rung in THIS process: a flop has ONE
  // reset_pin/initial slot, so a second rung on the same register (async SET plus
  // async RESET) has nowhere to go and must be refused by name, not left to
  // upass.attributes' generic "attribute is already set" conflict.
  absl::flat_hash_set<const slang::ast::ValueSymbol*> async_rung_regs;
  absl::flat_hash_set<std::pair<const slang::ast::ValueSymbol*, int64_t>> async_rung_bits;

  while (edges.size() > 1) {
    if (body->kind == StatementKind::Block) {
      body = &body->as<slang::ast::BlockStatement>().body;
      continue;
    }
    // A named block may carry local declarations before the reset if/else
    // (`begin : p int errs; if (!rst) ... end`). Hoist the declarations into the
    // prologue (lowered with the clocked body) and descend into the lone
    // conditional, so the reset-rung extraction still sees `if (rst) ... else`.
    if (body->kind == StatementKind::List) {
      const slang::ast::Statement* cond = nullptr;
      bool ok = true;
      std::vector<const slang::ast::Statement*> pre;
      for (const auto* sub : body->as<slang::ast::StatementList>().list) {
        if (sub->kind == StatementKind::Empty) {
          continue;
        }
        if (sub->kind == StatementKind::VariableDeclaration) {
          pre.push_back(sub);
        } else if (sub->kind == StatementKind::Conditional && cond == nullptr) {
          cond = sub;
        } else {
          ok = false;
          break;
        }
      }
      if (ok && cond != nullptr) {
        for (const auto* p : pre) {
          prologue.push_back(p);
        }
        body = cond;
        continue;
      }
    }
    if (body->kind != StatementKind::Conditional) {
      if (demote_reset_edges()) {
        break;
      }
      emit_unsupported(body->sourceRange, "unsupported-async-pattern", "expected `if (rst) ... else ...` rungs for the extra edge triggers",
                       "use a synchronous reset, or --reader yosys-slang");
      return;
    }
    const auto& cond_stmt = body->as<slang::ast::ConditionalStatement>();
    if (cond_stmt.conditions.size() != 1 || cond_stmt.conditions[0].pattern != nullptr || cond_stmt.ifFalse == nullptr) {
      if (demote_reset_edges()) {
        break;
      }
      emit_unsupported(body->sourceRange, "unsupported-async-pattern", "the async-reset if must have one plain condition and an else arm");
      return;
    }

    // Normalize the condition to (signal symbol, polarity).
    const slang::ast::Expression* cond = cond_stmt.conditions[0].expr;
    bool polarity = true;
    while (true) {
      if (cond->kind == ExpressionKind::UnaryOp) {
        const auto& un = cond->as<slang::ast::UnaryExpression>();
        if (un.op == slang::ast::UnaryOperator::LogicalNot || un.op == slang::ast::UnaryOperator::BitwiseNot) {
          polarity = !polarity;
          cond = &un.operand();
          continue;
        }
      }
      if (cond->kind == ExpressionKind::Conversion) {
        cond = &cond->as<slang::ast::ConversionExpression>().operand();
        continue;
      }
      if (cond->kind == ExpressionKind::BinaryOp) {
        const auto& bin = cond->as<slang::ast::BinaryExpression>();
        if (bin.op == slang::ast::BinaryOperator::Equality || bin.op == slang::ast::BinaryOperator::Inequality) {
          if (auto cv = try_eval(bin.right()); cv && cv->isInteger()) {
            const bool rhs_true = cv->isTrue();
            if (bin.op == slang::ast::BinaryOperator::Inequality ? rhs_true : !rhs_true) {
              polarity = !polarity;
            }
            cond = &bin.left();
            continue;
          }
        }
      }
      break;
    }
    auto cond_signal = plain_event_signal(*cond);
    if (!cond_signal) {
      if (demote_reset_edges()) {
        break;
      }
      emit_unsupported(cond->sourceRange, "unsupported-async-pattern", "the async-reset condition must be a plain signal, scalar struct field, or constant bit-select");
      return;
    }
    const auto* rst_sym = cond_signal->sym;

    // Match the condition signal to one of the extra edge triggers.
    size_t match = edges.size();
    for (size_t i = 0; i < edges.size(); ++i) {
      auto edge_signal = plain_event_signal(edges[i]->expr);
      if (edge_signal && edge_signal->sym == rst_sym && edge_signal->bit == cond_signal->bit && edge_signal->fields == cond_signal->fields) {
        match = i;
        break;
      }
    }
    if (match == edges.size()) {
      if (demote_reset_edges()) {
        break;
      }
      emit_unsupported(cond->sourceRange, "unsupported-async-pattern", "the async-reset condition does not name one of the edge triggers");
      return;
    }
    const bool edge_pos = edges[match]->edge == slang::ast::EdgeKind::PosEdge;
    if (edge_pos != polarity) {
      emit_warning(cond->sourceRange, "async-reset-polarity", "time", "the async-reset guard polarity does not match its edge trigger");
    }
    // A reset synchronizer drives the flop from a DERIVED module-level signal
    // (rst_int_ni = scanmode ? scan_reset_n : rst_ni), not a module input.
    // Accept an input OR a module-level net/var (tolg resolves its driver and
    // wires it to reset_pin). A local/block-scoped signal still has no stable
    // cut driver -> reject.
    if (!input_syms_.contains(rst_sym)) {
      if (!is_module_level(*rst_sym)) {
        if (demote_reset_edges()) {
          break;
        }
        emit_unsupported(cond->sourceRange, "unsupported-async-pattern", "the async reset must be a module input or a module-level signal");
        return;
      }
      if (!declared_.contains(rst_sym)) {
        declare_value_symbol(*rst_sym, /*force_reg=*/false);
      }
    }

    std::string reset_ref_name = lname_of(*rst_sym);
    if (cond_signal->bit || !cond_signal->fields.empty()) {
      // A flop reset_pin names one scalar graph signal; pointing it at the
      // selected vector's base silently changes `bus[k]` into "bus is nonzero".
      // Materialize the exact selected bit as a one-bit wire and use that wire
      // for the reset attribute. This also gives cgen a stable scalar name on
      // the next round trip.
      Reset_selection key{rst_sym, cond_signal->fields, cond_signal->bit};
      auto [it, fresh] = selected_reset_wires_.try_emplace(std::move(key));
      if (fresh) {
        it->second = unique_suffixed(reset_ref_name, "__async_reset");
        reset_ref_name = it->second;
        set_pending_loc(cond->sourceRange.start());
        builder_.create_declare_stmts(reset_ref_name, "wire", int_max_str(1, false), int_min_str(1, false));
        builder_.create_assign_stmts(reset_ref_name, lower_rvalue(*cond));
        clear_pending_loc();
      } else {
        reset_ref_name = it->second;
      }
    }

    // Whole-register nonblocking stores become reset/load values; reset
    // slices must be constant. Validate-and-collect first, emit after — a partial
    // emit would leave stray reset attrs behind when a later statement fails
    // the walk and the demote fallback lowers the arm synchronously instead.
    Reset_arm arm;
    auto& reset_stores = arm.stores;
    auto& async_loads = arm.loads;
    auto& partials = arm.partials;
    bool harvested = harvest_reset_arm(cond_stmt.ifTrue, arm, /*allow_loads=*/true, /*allow_mems=*/true);
    // A REGISTER MEMORY the arm writes takes this asynchronous reset only when
    // the memory lowering can state it exactly: one reset value per entry for
    // EVERY entry (a memory reset reloads the whole array; an entry the arm
    // skips would have to hold), this process the memory's only writer (the
    // memory gates ALL its write ports with the reset, and another process's
    // writes do not wait for it), the guard polarity equal to the edge (the
    // memory has one active level), and the FIRST rung: a later rung's arm runs
    // only while every earlier guard is inactive (`if (arst) .. else if (brst)
    // <memory reset>` leaves the memory alone while arst is held), and one reset
    // pin cannot say that. Anything else keeps the previous lowering below.
    // Checked here, before the queueing below: bailing out in the middle of it
    // would leave the SIBLING symbols queued in pending_async_resets_ while
    // this process is demoted to a synchronous reset.
    for (const auto& [sym, entries] : arm.mems) {
      if (!harvested) {
        break;
      }
      const auto writers = array_writer_count_.find(sym);
      const bool one_writer = writers != array_writer_count_.end() && writers->second == 1;
      const bool every = static_cast<int64_t>(entries.size()) == mem_info_.at(sym).size;
      harvested = !peeled_any && every && one_writer && edge_pos == polarity;
    }
    // The registers of a split variable have the rule of a memory: a later
    // rung waits for the earlier guards.
    // Slices that a loop resets stand for the whole register: with the others
    // left out they are a synchronous reset, as any loop in the arm was before.
    for (const auto& [sym, p] : partials) {
      const bool split = split_state_.contains(sym);
      harvested = harvested && !(peeled_any && split) && (split || !p.in_loop || p.complete());
    }
    for (const auto& [sym, expr] : async_loads) {
      harvested = harvested && !(peeled_any && split_state_.contains(sym));
    }
    if (harvested) {
      // A single process may cover the whole register, or generated sibling
      // processes may cover disjoint slices. Queue the latter until the entire
      // module has lowered; finalize_pending_async_resets requires exact whole-
      // register coverage under one reset control.
      for (const auto& [sym, p] : partials) {
        // The register of a split variable needs a value for the bits it
        // holds only, and those are known at the end too.
        const bool split = split_state_.contains(sym);
        auto& pending = split ? state_part(*sym)->reset : pending_async_resets_[sym];
        if (pending.parts.bits == 0) {
          pending.parts.bits = p.bits;
          pending.reset_ref = reset_ref_name;
          pending.edge_pos = edge_pos;
          pending.loc = cond_stmt.ifTrue.sourceRange.start();
        }
        if (pending.parts.bits != p.bits || pending.reset_ref != reset_ref_name || pending.edge_pos != edge_pos) {
          pending.invalid = true;
          continue;
        }
        for (const auto& sl : p.slices) {
          if (!pending.parts.add(sl.lo, sl.width, sl.value)) {
            pending.invalid = true;  // two processes reset the same bit
            break;
          }
        }
      }
    }
    if (!harvested) {
      if (demote_reset_edges()) {
        break;
      }
      emit_unsupported(cond_stmt.ifTrue.sourceRange, "unsupported-async-load",
                       "the async-reset arm requires whole-register nonblocking loads or constant reset slices");
      return;
    }
    {
      // Whole-register rungs conflict per register; a per-bit rung (independently
      // clocked vector bits) only conflicts with the same bit or a whole-register rung.
      std::vector<const slang::ast::ValueSymbol*> rung_syms;
      for (const auto& store : arm.bit_stores) {
        if (async_rung_regs.contains(store.sym) || async_rung_bits.contains(std::make_pair(store.sym, static_cast<int64_t>(store.bit)))) {
          emit_unsupported(cond_stmt.ifTrue.sourceRange, "dual-async-reset",
                           std::string("register '") + std::string(store.sym->name)
                               + "' has two asynchronous reset/set rungs (an async set AND an async reset): a flop has one reset_pin",
                           "keep one asynchronous rung and make the other synchronous, or split the state");
          return;
        }
      }
      for (const auto& [sym, init_text] : reset_stores) {
        rung_syms.push_back(sym);
      }
      for (const auto& [sym, expr] : async_loads) {
        rung_syms.push_back(sym);
      }
      for (const auto& [sym, entries] : arm.mems) {
        rung_syms.push_back(sym);  // a memory has one reset pin too
      }
      for (const auto* sym : rung_syms) {
        bool bit_overlap = false;
        for (const auto& [bsym, bit] : async_rung_bits) {
          bit_overlap = bit_overlap || bsym == sym;
        }
        if (async_rung_regs.contains(sym) || bit_overlap) {
          emit_unsupported(cond_stmt.ifTrue.sourceRange, "dual-async-reset",
                           std::string("register '") + std::string(sym->name)
                               + "' has two asynchronous reset/set rungs (an async set AND an async reset): a flop has one reset_pin",
                           "keep one asynchronous rung and make the other synchronous, or split the state");
          return;
        }
      }
      for (const auto& [sym, p] : partials) {
        rung_syms.push_back(sym);  // the queued ones too
      }
      if (peeled_any && (!rung_syms.empty() || !arm.bit_stores.empty())) {
        const auto* sym = rung_syms.empty() ? arm.bit_stores.front().sym : rung_syms.front();
        emit_unsupported(
            cond_stmt.ifTrue.sourceRange, "async-reset-priority",
            absl::StrCat("register '", sym->name, "' has an asynchronous reset that waits for another one, which leaves it alone: a flop has one reset_pin"),
            "write the register in a process of its own, with the reset that applies to it");
        return;
      }
      async_rung_regs.insert(rung_syms.begin(), rung_syms.end());
      for (const auto& store : arm.bit_stores) {
        async_rung_bits.insert(std::make_pair(store.sym, static_cast<int64_t>(store.bit)));
      }
    }
    for (const auto& [sym, p] : partials) {
      proc_reset_regs_.emplace(sym, false);  // the queued ones too
    }
    for (const auto& store : arm.bit_stores) {
      emit_reg_reset_attrs(*store.sym, store.value, reset_ref_name, edge_pos, false, true, store.bit);
    }
    for (const auto& [sym, init_text] : reset_stores) {
      proc_reset_regs_.emplace(sym, false);
      emit_reg_reset_attrs(*sym, init_text, reset_ref_name, edge_pos);
    }

    for (const auto& [sym, expr] : async_loads) {
      auto ti = tinfo(sym->getType());
      auto value = fit_wrap(lower_rvalue(*expr), ti.bits, ti.is_signed);
      if (const auto* part = state_part(*sym)) {
        value = extract_field(value, part->lo, static_cast<int>(part->bits));
      }
      proc_reset_regs_.emplace(sym, false);
      emit_reg_reset_attrs(*sym, value, reset_ref_name, edge_pos, true);
    }
    for (const auto& [sym, entries] : arm.mems) {
      emit_mem_async_reset(*sym, entries, reset_ref_name, edge_pos);
    }

    // Peeling the reset arm into per-register attributes must not discard the
    // process-level hold semantics for state that is intentionally NOT reset:
    //
    //   always_ff @(posedge clk or negedge rst_n)
    //     if (!rst_n) ptr <= 0; else if (push) mem[ptr] <= data;
    //
    // `mem` has no reset value, but it still cannot write while reset is held.
    // Keep every peeled reset's inactive condition around the residual body.
    // Reset-bearing flops also receive this redundant data-path gate; their
    // async reset attribute remains authoritative while reset is active.
    auto inactive_guard = booleanize(reset_ref_name);
    if (polarity) {
      inactive_guard = mark_bool(builder_.create_log_not_stmts(inactive_guard));
    }
    inactive_async_guards.push_back(std::move(inactive_guard));

    edges.erase(edges.begin() + static_cast<std::ptrdiff_t>(match));
    body = cond_stmt.ifFalse;
    peeled_any = true;  // a demote after this point would drop this reset — gate (1)
  }

  // ── Synchronous reset: the typical Verilog spelling ──────────────────────
  //     always_ff @(posedge clk) if (rst) q <= C; else q <= d;
  // carries no extra edge trigger to key on, so the rung loop above never sees
  // it and this reader lowered the guard as ordinary clocked logic. The
  // register then had NO reset in LiveHD's vocabulary: `initial-without-reset`
  // fired on a register that is plainly reset, latch_contract's
  // reset_input_ports reported no reset port for the definition, and a
  // declaration initializer that CONTRADICTS the reset value could not be
  // diagnosed (emit_reg_reset_attrs never ran for it) -- the initializer
  // silently won, so `reg [7:0] r = 8'hA5;` + `if (rst) r <= 8'h00;` reset the
  // compiled model to a5 where the source resets to 00.
  //
  // Peel it into the same per-reg attrs the async rungs use, with `sync=true`.
  // The guard is deliberately conservative, and every rejection falls through
  // to the previous lowering rather than erroring -- recognition may not turn a
  // legal design into a failure:
  //   * nothing was peeled asynchronously (one Flop has ONE reset_pin);
  //   * the condition reduces to a plain, module-visible 1-bit signal whose
  //     name is reset-like by the SHARED token test (str_tools, the same one
  //     the async demotion and the LEC reset harness use) -- so an ordinary
  //     `if (enable) q <= 0; else ...` is NOT reclassified as a reset;
  //   * there is an else arm to carry the residual body;
  //   * the arm assigns only CONSTANTS, covering each register exactly (a
  //     runtime value under a clocked `if` is data, not a reset value);
  //   * no register in the arm already carries a reset.
  if (!peeled_any) {
    std::vector<const slang::ast::Statement*> sync_pre;
    const slang::ast::Statement* cand = body;
    while (true) {
      if (cand->kind == StatementKind::Block) {
        cand = &cand->as<slang::ast::BlockStatement>().body;
        continue;
      }
      if (cand->kind == StatementKind::List) {
        // Same shape the rung loop accepts: local declarations may precede the
        // lone conditional and lower with the clocked body.
        const slang::ast::Statement* only = nullptr;
        std::vector<const slang::ast::Statement*> pre;
        bool ok = true;
        for (const auto* sub : cand->as<slang::ast::StatementList>().list) {
          if (sub->kind == StatementKind::Empty) {
            continue;
          }
          if (sub->kind == StatementKind::VariableDeclaration) {
            pre.push_back(sub);
          } else if (sub->kind == StatementKind::Conditional && only == nullptr) {
            only = sub;
          } else {
            ok = false;
            break;
          }
        }
        if (ok && only != nullptr) {
          sync_pre.insert(sync_pre.end(), pre.begin(), pre.end());
          cand = only;
          continue;
        }
      }
      break;
    }
    // `block_writes` set: `candidate` is an else-less conditional of the process body (the Migen/LiteX
    // spelling `...body...; if (rst) begin q <= C; ... end; ...unreset regs...`) and `later_writes` holds every
    // register written by the statements after it. Last write wins, so while the guard holds each register of
    // the arm that no later statement writes takes its constant whatever the body wrote: a synchronous reset.
    // The body is retained as written, and the reset attribute only adds the control role. Narrower than the
    // else form: the guard signal must not be written by the process (`block_writes` holds every write), no
    // register of the arm may be written after it, the arm must use nonblocking stores only, and a
    // declaration initializer that disagrees with the reset value declines the peel instead of failing.
    const auto recognize_sync = [&](const slang::ast::Statement* candidate, bool retain_body,
                                    const absl::flat_hash_set<const slang::ast::ValueSymbol*>* block_writes = nullptr,
                                    const absl::flat_hash_set<const slang::ast::ValueSymbol*>* later_writes = nullptr) {
      const bool trailing = block_writes != nullptr;
      const slang::ast::ConditionalStatement* cs = candidate->kind == StatementKind::Conditional ? &candidate->as<slang::ast::ConditionalStatement>() : nullptr;
      if (cs != nullptr && cs->conditions.size() == 1 && cs->conditions[0].pattern == nullptr && (trailing ? cs->ifFalse == nullptr : cs->ifFalse != nullptr)) {
        // Normalize to (signal, active-high polarity), as the async rung does.
        const slang::ast::Expression* cond = cs->conditions[0].expr;
        bool polarity = true;
        while (true) {
          if (cond->kind == ExpressionKind::UnaryOp) {
            const auto& un = cond->as<slang::ast::UnaryExpression>();
            if (un.op == slang::ast::UnaryOperator::LogicalNot || un.op == slang::ast::UnaryOperator::BitwiseNot) {
              polarity = !polarity;
              cond = &un.operand();
              continue;
            }
          }
          if (cond->kind == ExpressionKind::Conversion) {
            cond = &cond->as<slang::ast::ConversionExpression>().operand();
            continue;
          }
          if (cond->kind == ExpressionKind::BinaryOp) {
            const auto& bin = cond->as<slang::ast::BinaryExpression>();
            if (bin.op == slang::ast::BinaryOperator::Equality || bin.op == slang::ast::BinaryOperator::Inequality) {
              if (auto cv = try_eval(bin.right()); cv && cv->isInteger()) {
                const bool rhs_true = cv->isTrue();
                if (bin.op == slang::ast::BinaryOperator::Inequality ? rhs_true : !rhs_true) {
                  polarity = !polarity;
                }
                cond = &bin.left();
                continue;
              }
            }
          }
          break;
        }
        auto sig = plain_event_signal(*cond);
        const auto* rst_sym = (sig && !sig->bit && sig->fields.empty()) ? sig->sym : nullptr;
        const bool visible = rst_sym != nullptr && (input_syms_.contains(rst_sym) || is_module_level(*rst_sym));
        if (visible && rst_sym->getType().getBitWidth() == 1 && is_reset_like_name(rst_sym->name)) {
          Reset_arm arm;
          bool ok = harvest_reset_arm(cs->ifTrue, arm, /*allow_loads=*/false) && arm.loads.empty() && arm.bit_stores.empty();
          // No cross-process queue for synchronous resets. Leave incomplete writes in the data logic.
          ok = ok && arm.partials.empty();
          for (const auto& [sym, value] : arm.stores) {
            (void)value;
            if (reset_attr_syms_.contains(sym) || split_state_.contains(sym) || mem_syms_.contains(sym)) {
              // Per-port Memory lowering has no reset-pin transition: its
              // `initial` only initializes power-on contents. Keep a synchronous
              // memory reset as an ordinary guarded write, including subsequent
              // reset assertions after data has been stored. Peeling this arm
              // would retain only `!reset && enable` writes and lose the reset.
              ok = false;  // already reset, one of several registers, or native memory
              break;
            }
            if (trailing && later_writes->contains(sym)) {
              ok = false;  // a later statement overrides the reset value
              break;
            }
            if (trailing) {
              if (const auto init = reg_init_vals_.find(sym); init != reg_init_vals_.end()) {
                const auto decl_val = Dlop::from_pyrope(init->second);
                const auto reset_val = Dlop::from_pyrope(value);
                if (!decl_val || !reset_val || decl_val->is_invalid() || reset_val->is_invalid() || !decl_val->eq_op(*reset_val)->is_known_true()) {
                  ok = false;  // the else-less form is only recognised, never a new reset-init-mismatch error
                  break;
                }
              }
            }
          }
          if (ok && trailing) {
            Write_collector arm_writes;
            cs->ifTrue.visit(arm_writes);
            ok = arm_writes.blocking.empty() && !block_writes->contains(rst_sym);
          }
          if (ok && !arm.stores.empty()) {
            if (!input_syms_.contains(rst_sym) && !declared_.contains(rst_sym)) {
              declare_value_symbol(*rst_sym, /*force_reg=*/false);
            }
            const std::string reset_ref_name = lname_of(*rst_sym);
            for (const auto& [sym, value] : arm.stores) {
              proc_reset_regs_[sym] = true;
              emit_reg_reset_attrs(*sym, value, reset_ref_name, /*edge_pos=*/polarity, /*initial_is_ref=*/false, /*async=*/false);
            }
            // Independent conditionals in one process retain their original
            // guards. The reset attribute is redundant with the constant arm,
            // but preserves the control role for synthesis and placement.
            if (retain_body) {
              return;
            }
            // The residual body must still not write while reset is held: a
            // register the arm does NOT reset (a memory, say) only updates in the
            // else arm. Same gate the async peel installs, and harmlessly
            // redundant on the reset-bearing flops (their reset attr wins).
            auto inactive_guard = booleanize(reset_ref_name);
            if (polarity) {
              inactive_guard = mark_bool(builder_.create_log_not_stmts(inactive_guard));
            }
            inactive_async_guards.push_back(std::move(inactive_guard));
            for (const auto* p : sync_pre) {
              prologue.push_back(p);
            }
            body = cs->ifFalse;
          }
        }
      }
    };
    if (cand->kind == StatementKind::List) {
      // Generated RTL often puts one reset conditional per register in a
      // single always block. Only attach reset attributes when these writes
      // are independent: a later write must not override an earlier reset,
      // and blocking assignments must not change its guard within the block.
      absl::flat_hash_set<const slang::ast::ValueSymbol*> written;
      bool independent = true;
      for (const auto* sub : cand->as<slang::ast::StatementList>().list) {
        if (sub->kind == StatementKind::Empty) {
          continue;
        }
        if (sub->kind != StatementKind::Conditional) {
          independent = false;
          break;
        }
        Write_collector writes;
        sub->visit(writes);
        independent &= writes.blocking.empty();
        for (const auto* sym : writes.nonblocking) {
          independent &= written.insert(sym).second;
        }
      }
      if (independent) {
        for (const auto* sub : cand->as<slang::ast::StatementList>().list) {
          recognize_sync(sub, /*retain_body=*/true);
        }
      } else {
        // Not independent conditionals: the body may still hold an else-less reset conditional that no later
        // statement overrides. Walk backwards so each candidate knows what the statements after it write.
        Write_collector all_writes;
        cand->visit(all_writes);
        absl::flat_hash_set<const slang::ast::ValueSymbol*> block_writes = std::move(all_writes.blocking);
        block_writes.insert(all_writes.nonblocking.begin(), all_writes.nonblocking.end());
        absl::flat_hash_set<const slang::ast::ValueSymbol*> later_writes;
        const auto& list = cand->as<slang::ast::StatementList>().list;
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
          const auto* sub = *it;
          if (sub->kind == StatementKind::Conditional) {
            recognize_sync(sub, /*retain_body=*/true, &block_writes, &later_writes);
          }
          Write_collector writes;
          sub->visit(writes);
          later_writes.insert(writes.blocking.begin(), writes.blocking.end());
          later_writes.insert(writes.nonblocking.begin(), writes.nonblocking.end());
        }
      }
    } else {
      recognize_sync(cand, /*retain_body=*/false);
    }
  }

  lower_ff_process(*edges[0], *body, prologue, inactive_async_guards);
}

// Harvest a reset ARM: every statement must store a CONSTANT into a register
// (whole-register, or constant slices that together cover it). Shared by the
// asynchronous rung peel and the synchronous-reset recognition below so the two
// cannot drift apart. `allow_loads` admits an async LOAD (a runtime value the
// reset arm drives); a synchronous arm rejects it, because a runtime value
// under a clocked `if` is ordinary data with no `initial` to ride on.
// Validate-and-collect: the caller emits nothing until the whole arm harvests,
// so a partial walk leaves no stray reset attrs behind.
bool Slang_module_state::Reset_slices::add(int64_t lo, int64_t width, const slang::SVInt& value) {
  if (width <= 0 || lo < 0 || static_cast<uint64_t>(lo + width) > bits) {
    return false;
  }
  for (const auto& sl : slices) {
    if (lo < sl.lo + sl.width && sl.lo < lo + width) {
      return false;  // overlapping writes: last-wins ordering is not modelled here
    }
  }
  // `resize` truncates or (sign-)extends exactly as the verilog assignment
  // context does, and keeps the x/z bits `SVInt::set` needs below.
  slices.push_back({lo, width, value.resize(static_cast<slang::bitwidth_t>(width))});
  return true;
}

// Writes within one reset arm take effect in source order. Keep the untouched
// ends of earlier writes, including their x/z bits, until the final fold.
bool Slang_module_state::Reset_slices::write(int64_t lo, slang::SVInt value) {
  const int64_t width = value.getBitWidth();
  const auto hi = lo + width;
  if (lo < 0 || width <= 0 || static_cast<uint64_t>(hi) > bits) {
    return false;
  }
  for (size_t i = 0; i < slices.size();) {
    const auto& old = slices[i];
    const auto end = old.lo + old.width;
    if (end <= lo || hi <= old.lo) {
      ++i;
      continue;
    }
    auto prior = std::move(slices[i]);
    if (i + 1 != slices.size()) {
      slices[i] = std::move(slices.back());
    }
    slices.pop_back();
    if (prior.lo < lo) {
      slices.push_back({prior.lo, lo - prior.lo, prior.value.slice(lo - prior.lo - 1, 0)});
    }
    if (hi < end) {
      slices.push_back({hi, end - hi, prior.value.slice(prior.width - 1, hi - prior.lo)});
    }
  }
  slices.push_back({lo, width, std::move(value)});
  return true;
}

bool Slang_module_state::Reset_slices::complete() const {
  if (bits == 0 || slices.empty()) {
    return false;
  }
  uint64_t covered = 0;
  for (const auto& sl : slices) {
    covered += static_cast<uint64_t>(sl.width);
  }
  // The slices are disjoint and in range, so a full bit
  // count is exact coverage of [0, bits).
  return covered == bits;
}

slang::SVInt Slang_module_state::Reset_slices::assemble() const {
  // SVInt::concat is the only unknown-EXACT way to join the slices in this
  // slang: it copies the unknown half verbatim (x stays x, z stays z), while
  // `SVInt::set` on a known accumulator hits a `memcpy(dst, src,
  // getNumWords())` that passes a WORD count as a BYTE count
  // (source/numeric/SVInt.cpp:1516) and wipes everything past bit 8, and
  // `operator|` normalizes z to x. The first operand supplies the MSB, so
  // walk the slices high-to-low. complete() has already proved they tile
  // [0, bits) exactly, which makes the result exactly `bits` wide.
  std::vector<const Slice*> ordered;
  ordered.reserve(slices.size());
  for (const auto& sl : slices) {
    ordered.push_back(&sl);
  }
  std::sort(ordered.begin(), ordered.end(), [](const Slice* a, const Slice* b) { return a->lo > b->lo; });
  std::vector<slang::SVInt> ops;
  ops.reserve(ordered.size());
  for (const auto* sl : ordered) {
    ops.push_back(sl->value);
  }
  auto out = slang::SVInt::concat(std::span<slang::SVInt const>(ops.data(), ops.size()));
  // Spell the fold UNSIGNED even for a signed register. It reads oddly next
  // to the whole-register store path (`reg q:s8:[initial=240]` where that path
  // prints `-16`), but a NEGATIVE value here is a silent miscompile past 62
  // bits: inou/cgen's const_to_verilog only re-emits a negative as two's
  // complement while `is_just_i64()` holds (get_signed_bits() <= 62), and past
  // that `Dlop::to_verilog()` DROPS THE SIGN and prints the bare magnitude, so
  // a signed reg wider than that resets to the negation of the right value
  // (LEC-refuted on a 96-bit reg). The unsigned magnitude always round-trips.
  out.setSigned(false);
  return out;
}

bool Slang_context::harvest_reset_arm(const slang::ast::Statement& arm, Reset_arm& out, bool allow_loads, bool allow_mems) {
  using slang::ast::ExpressionKind;
  using slang::ast::StatementKind;
  // REGISTER-MEMORY entries (`allow_mems`, the asynchronous rung only):
  // `m[k] <= C` on a memory declare_unpacked lowered natively. The values are
  // collected per entry (last write wins, as the updates apply in program
  // order); whether they cover the whole memory is the caller's question. A
  // write outside the declared range does nothing in Verilog and is skipped.
  // An x/z value has no memory reset spelling and declines the arm.
  int loop_depth = 0;  // inside a harvested `for`: only entries and slices may be written
  auto mem_entry = [&](const slang::ast::Expression& lhs, const slang::ast::ValueSymbol& sym, const slang::SVInt& value) -> bool {
    const auto& mi = mem_info_.at(&sym);
    std::vector<const slang::ast::Expression*> sels;
    const auto* base = peel_unpacked_chain(lhs, sels);
    if (base->kind != ExpressionKind::NamedValue || &base->as<slang::ast::NamedValueExpression>().symbol != &sym || sels.size() != mi.rank()
        || lhs.type->getCanonicalType().isUnpackedArray() || value.hasUnknown()) {
      return false;  // a sub-array, a part of an element, or an unknown value
    }
    // Row-major linear entry, exactly as build_unpacked_address folds it.
    int64_t entry = 0;
    bool inside = true;
    for (size_t k = 0; k < sels.size(); ++k) {
      const auto d = mi.dims.empty() ? Mem_info::Dim{mi.lower, mi.size} : mi.dims[k];
      const auto ci = try_eval_int(*sels[k]);
      if (!ci) {
        return false;
      }
      inside = inside && *ci >= d.lower && *ci - d.lower < d.width;
      entry = entry * d.width + (*ci - d.lower);
    }
    if (!inside) {
      return true;
    }
    auto v = value.resize(static_cast<slang::bitwidth_t>(mi.elem_bits));
    v.setSigned(false);  // unsigned spelling, as Reset_slices::assemble explains
    auto it = std::find_if(out.mems.begin(), out.mems.end(), [&](const auto& m) { return m.first == &sym; });
    if (it == out.mems.end()) {
      out.mems.emplace_back(&sym, std::map<int64_t, slang::SVInt>{});
      it = std::prev(out.mems.end());
    }
    it->second.insert_or_assign(entry, std::move(v));
    return true;
  };
  // Resolve selectors while the loop variables are live. Apply nonblocking
  // writes after blocking writes, in source order within each group.
  struct Reset_write {
    const slang::ast::ValueSymbol* sym;
    uint64_t bits;
    int64_t lo;
    slang::SVInt value;
    bool in_loop;
  };
  std::vector<Reset_write> immediate, deferred;
  std::function<bool(const slang::ast::Expression&, const slang::SVInt&, bool)> harvest_constant
      = [&](const slang::ast::Expression& lhs, const slang::SVInt& value, bool nonblocking) -> bool {
    if (lhs.kind == ExpressionKind::Concatenation) {
      // Match assign_to: the rightmost destination receives the low bits.
      // Keep SVInt slices (rather than a host integer) so wide constants and
      // nested concatenations retain every bit and each leaf's signedness.
      const auto bits = lhs.type->getBitWidth();
      if (bits == 0) {
        return false;
      }
      const auto packed = value.resize(bits);
      auto ops = lhs.as<slang::ast::ConcatenationExpression>().operands();
      int32_t offset = 0;
      for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        const auto& dest = **it;
        const auto width = dest.type->getBitWidth();
        if (width == 0) {
          return false;
        }
        auto part = packed.slice(offset + width - 1, offset);
        part.setSigned(dest.type->isSigned());
        if (!harvest_constant(dest, part, nonblocking)) {
          return false;
        }
        offset += width;
      }
      return true;
    }
    const auto* sym = lhs_base_symbol(lhs);
    if (sym == nullptr || !reg_syms_.contains(sym)) {
      return false;
    }
    if (allow_mems && mem_decl_init_.contains(sym)) {
      return mem_entry(lhs, *sym, value);
    }
    const bool split = split_state_.contains(sym);
    if (loop_depth > 0 && !split && !flat_array_syms_.contains(sym) && (lhs.kind == ExpressionKind::NamedValue || bit_regs_.contains(sym))) {
      return false;  // an iteration of a harvested loop resets a part of its own
    }
    if (bit_regs_.contains(sym)) {
      Packed_lv lv;
      if (!resolve_packed_lvalue(lhs, lv) || !lv.dyn_off.empty() || lv.const_off < 0
          || lv.const_off + lv.width > static_cast<int64_t>(sym->getType().getBitWidth())) {
        return false;
      }
      const auto packed = value.resize(lv.width);
      for (int64_t bit = 0; bit < lv.width; ++bit) {
        out.bit_stores.push_back({sym, lv.const_off + bit, const_text(packed.slice(bit, bit))});
      }
      return true;
    }
    auto& writes = nonblocking ? deferred : immediate;
    const auto reg_bits = split || held_as_bits(*sym) ? static_cast<slang::bitwidth_t>(tinfo(sym->getType()).bits) : sym->getType().getBitWidth();
    if (!reg_bits) {
      return false;
    }
    if (lhs.kind == ExpressionKind::NamedValue) {
      writes.push_back({sym, reg_bits, 0, value.resize(reg_bits), false});
      if (!split && is_tracked(*sym)) {
        writes.push_back({&drive_symbol(*sym), reg_bits, 0, drive_digits(writes.back().value), false});
      }
      return true;
    }
    // Resolve packed slices exactly as ordinary writes, including the
    // flattened offsets of multi-dimensional packed arrays.
    if (lhs.kind != ExpressionKind::ElementSelect && lhs.kind != ExpressionKind::RangeSelect && lhs.kind != ExpressionKind::MemberAccess) {
      return false;
    }
    Packed_lv lv;
    if (!resolve_packed_lvalue(lhs, lv) || lv.base != sym || !lv.dyn_off.empty()) {
      return false;
    }
    // The bits outside the declared range are not written.
    const auto lo = std::max(lv.const_off, lv.reach_lo);
    const auto hi = std::min(lv.const_off + lv.width, lv.reach_hi + 1);
    if (lo >= hi) {
      return true;
    }
    const auto placed = [&](const slang::SVInt& v) {
      return v.resize(static_cast<slang::bitwidth_t>(lv.width)).slice(static_cast<int32_t>(hi - lv.const_off - 1), static_cast<int32_t>(lo - lv.const_off));
    };
    writes.push_back({sym, reg_bits, lo, placed(value), loop_depth > 0});
    if (is_tracked(*sym)) {
      writes.push_back({&drive_symbol(*sym), reg_bits, lo, placed(drive_digits(value)), loop_depth > 0});
    }
    return true;
  };
  std::function<bool(const slang::ast::Statement&)> harvest = [&](const slang::ast::Statement& s) -> bool {
    switch (s.kind) {
      case StatementKind::Empty: return true;
      case StatementKind::Block: return harvest(s.as<slang::ast::BlockStatement>().body);
      case StatementKind::List : {
        for (const auto* sub : s.as<slang::ast::StatementList>().list) {
          if (!harvest(*sub)) {
            return false;
          }
        }
        return true;
      }
      case StatementKind::Conditional: {
        // Reset arms commonly guard config-dependent regs with a compile-time
        // `if` (e.g. `if (CVA6Cfg.RVZCMT) ...`, `if (FPGA_ALTERA) ...`). Fold
        // the constant condition and harvest only the taken branch.
        const auto& cs = s.as<slang::ast::ConditionalStatement>();
        if (cs.conditions.size() != 1 || cs.conditions[0].pattern != nullptr) {
          return false;
        }
        auto cv = try_eval(*cs.conditions[0].expr);
        if (!cv || !cv->isInteger()) {
          return false;  // a non-constant reset guard has no flop lowering
        }
        if (cv->isTrue()) {
          return harvest(cs.ifTrue);
        }
        return cs.ifFalse == nullptr ? true : harvest(*cs.ifFalse);
      }
      case StatementKind::ExpressionStatement: {
        const auto& e = s.as<slang::ast::ExpressionStatement>().expr;
        if (e.kind != ExpressionKind::Assignment) {
          return false;
        }
        const auto& as = e.as<slang::ast::AssignmentExpression>();
        // NOTE (provenance, deferred): a bare `q <= PKG_PARAM` reset load
        // still FOLDS here — carrying the name through the `initial` attr as
        // a ref mis-resolves on recompile (LEC-refuted), so it needs the
        // attr-resolution work first (see provenance.md M6).
        auto cv = try_eval_const_net(as.right());
        if (cv && cv->isUnpacked() && flat_array_syms_.contains(lhs_base_symbol(as.left()))) {
          // The first element of an array or struct value holds the top bits.
          std::vector<slang::SVInt> leaves;
          const auto collect = [&](const auto& self, const slang::ConstantValue& value) -> bool {
            if (value.isInteger()) {
              leaves.push_back(value.integer());
              return true;
            }
            return value.isUnpacked() && std::ranges::all_of(value.elements(), [&](const auto& element) { return self(self, element); });
          };
          if (collect(collect, *cv) && !leaves.empty()) {
            cv = slang::SVInt::concat(std::span<slang::SVInt const>(leaves.data(), leaves.size()));
          }
        }
        if (!cv || !cv->isInteger()) {
          const auto* sym = lhs_base_symbol(as.left());
          if (sym == nullptr || !reg_syms_.contains(sym)) {
            return false;
          }
          if (as.isNonBlocking() && as.left().kind == ExpressionKind::NamedValue && !sym->getType().isUnpackedArray() && !packed_mem_regs_.contains(sym)
              && loop_depth == 0) {
            if (!allow_loads) {
              return false;  // a runtime SYNC reset value is ordinary data, not a reset
            }
            out.loads.emplace_back(sym, &as.right());
            return true;
          }
          return false;
        }
        return harvest_constant(as.left(), cv->integer(), as.isNonBlocking());
      }
      case StatementKind::VariableDeclaration:
        // A header-declared counter (`for (int i = 0; ...)`): slang wraps the
        // loop in an implicit block that declares it first. The loop below
        // binds it again from its initializer.
        return allow_mems && elaboration_counters_.contains(&s.as<slang::ast::VariableDeclStatement>().symbol);
      case StatementKind::ForLoop: {
        // `for (k = 0; k < N; k = k + 1) m[k] <= C(k);` -- the usual spelling of
        // a whole-memory reset. Walk it at elaboration time, as
        // collect_initial_values does for an `initial` loop: each counter is an
        // EvalContext local, so the selectors and values fold per iteration.
        // Peeling the arm drops the loop, and with it the loop's own writes to
        // its counters, so every counter must be an elaboration counter (no
        // use outside the loops that bind it).
        if (!allow_mems || !eval_ctx_) {
          return false;
        }
        const auto& loop = s.as<slang::ast::ForLoopStatement>();
        std::vector<const slang::ast::ValueSymbol*> locals;
        bool ok = loop.stopExpr != nullptr && !loop.steps.empty();
        for (const auto* lv : loop.loopVars) {
          slang::ConstantValue init;
          if (const auto* ie = lv->getInitializer()) {
            if (auto cv = try_eval(*ie)) {
              init = *cv;
            }
          }
          if (!ok || init.bad() || !elaboration_counters_.contains(lv)) {
            ok = false;
            break;
          }
          eval_ctx_->createLocal(lv, init);
          locals.push_back(lv);
        }
        if (ok && loop.loopVars.empty()) {
          for (const auto* ie : loop.initializers) {
            if (ie->kind != ExpressionKind::Assignment || ie->as<slang::ast::AssignmentExpression>().left().kind != ExpressionKind::NamedValue) {
              ok = false;
              break;
            }
            const auto& assign = ie->as<slang::ast::AssignmentExpression>();
            const auto& sym = assign.left().as<slang::ast::NamedValueExpression>().symbol;
            auto cv = try_eval(assign.right());
            if (!cv || !elaboration_counters_.contains(&sym)) {
              ok = false;
              break;
            }
            eval_ctx_->createLocal(&sym, *cv);
            locals.push_back(&sym);
          }
        }
        ++loop_depth;
        for (int iterations = 0; ok; ++iterations) {
          auto stop = iterations < options_.unroll_limit ? try_eval(*loop.stopExpr) : std::nullopt;
          if (!stop || !stop->isTrue()) {
            ok = stop.has_value();  // false: over the unroll limit, or a stop test that does not fold
            break;
          }
          ok = harvest(loop.body);
          for (const auto* step : loop.steps) {
            ok = ok && try_eval(*step).has_value();
          }
        }
        --loop_depth;
        for (const auto* lv : locals) {
          eval_ctx_->deleteLocal(lv);
        }
        return ok;
      }
      default: return false;
    }
  };
  if (!harvest(arm)) {
    return false;
  }
  absl::flat_hash_map<const slang::ast::ValueSymbol*, Reset_slices> constants;
  std::vector<const slang::ast::ValueSymbol*> order;
  for (auto* writes : {&immediate, &deferred}) {
    for (auto& w : *writes) {
      auto& parts = constants[w.sym];
      if (parts.slices.empty()) {
        order.push_back(w.sym);
        parts.bits = w.bits;
      }
      parts.in_loop |= w.in_loop;
      if (!parts.write(w.lo, std::move(w.value))) {
        return false;
      }
    }
  }
  // Emit exactly one value per complete register. Leave split state and
  // partial coverage for the caller's per-process ownership checks.
  for (const auto* sym : order) {
    auto& parts = constants.at(sym);
    if (split_state_.contains(sym) || !parts.complete()) {
      out.partials.emplace_back(sym, std::move(parts));
    } else {
      out.stores.emplace_back(sym, parts.slices.size() == 1 ? const_text(parts.slices.front().value) : const_text(parts.assemble()));
    }
  }
  return true;
}

void Slang_context::emit_reg_reset_attrs(const slang::ast::ValueSymbol& sym, std::string_view initial, std::string_view reset_ref, bool edge_pos,
                                         bool initial_is_ref, bool async, int64_t bit) {
  declare_reg(sym);  // ensure declared (hoisting normally did)
  // Of a split variable, `initial` is the value of the register that the current process writes.
  auto* part = state_part(sym);
  if (part != nullptr && std::exchange(part->has_reset, true)) {
    emit_unsupported(sym.location, "dual-async-reset", absl::StrCat("a register of '", sym.name, "' has two asynchronous resets: a flop has one reset_pin"),
                     "keep one asynchronous reset and make the other synchronous, or split the state");
    return;
  }
  if (!initial_is_ref && reset_ref != "false" && is_tracked(sym) && !reg_init_vals_.contains(&sym) && initial.starts_with("0ub")
      && initial.find_first_not_of('?', 3) == std::string_view::npos) {
    // Reset to z: only the companion has a value to restore.
    emit_reg_reset_attrs(sym, initial, "false", /*edge_pos=*/true, /*initial_is_ref=*/false, /*async=*/false, bit);
    return;
  }
  // A declaration initializer and an explicit reset value both ride the ONE
  // `initial` pin -- power-on value IS the reset value, the same contract
  // upass.tolg already enforces for a reg ARRAY (`= <const>` next to
  // `initial=`: "two different values is a contradiction, not an override").
  // Two DIFFERENT values cannot both be represented, and silently keeping one
  // of them is a miscompile in whichever direction the path happens to take:
  //   reg [7:0] r = 8'hA5;
  //   always_ff @(posedge clk or posedge rst) if (rst) r <= 8'h00; else ...
  // dropped the a5 here, while the synchronous spelling of the same clash kept
  // the a5 and reset to it instead of to 00 (measured: the source resets to 00,
  // the compiled model to a5). Refuse it rather than pick.
  // A packed array lowered as a memory keeps its power-on contents per entry.
  std::string power_on;
  const std::map<int64_t, slang::SVInt>* contents = nullptr;
  if (auto it = reg_init_vals_.find(&sym); it != reg_init_vals_.end()) {
    power_on = it->second;
  } else if (auto mit = mem_init_vals_.find(&sym); reset_ref != "false" && mit != mem_init_vals_.end() && packed_mem_regs_.contains(&sym)) {
    const auto& mi = mem_info_.at(&sym);
    contents = &mit->second;
    power_on = packed_mem_contents(*contents, mi.size, mi.elem_bits, !mi.descending);
  }
  if (!power_on.empty()) {
    // A runtime async-LOAD value is never the constant power-on value, so it
    // clashes by construction; two constants clash only when they differ.
    bool agrees = false;
    if (contents != nullptr) {
      // Only what the source specifies can clash.
      const auto& mi = mem_info_.at(&sym);
      agrees = !initial_is_ref && bit < 0 && contents_agree(*contents, initial, mi.size, mi.elem_bits, !mi.descending);
    } else if (!initial_is_ref) {
      auto decl_val = Dlop::from_pyrope(power_on);
      auto reset_val = Dlop::from_pyrope(initial);
      if (part != nullptr && decl_val && reset_val && !decl_val->is_invalid() && !reset_val->is_invalid()) {
        // Only the bits this register holds, and the source gives a value, can clash.
        agrees = std::ranges::all_of(part->owned.at, [&](const auto& r) {
          const auto of = [](const auto& value, int64_t lo, int64_t hi) { return value->get_mask_op_opt(static_cast<int>(lo), static_cast<int>(hi)); };
          return !of(decl_val, r.first, r.second)->eq_op(*of(reset_val, r.first - part->lo, r.second - part->lo))->is_known_false();
        });
      } else if (bit >= 0 && decl_val && !decl_val->is_invalid()) {
        decl_val = decl_val->get_mask_op_opt(bit, bit + 1);
      } else if (const auto width = static_cast<int>(sym.getType().getBitstreamWidth()); bit < 0 && decl_val && reset_val && !decl_val->is_invalid()
                                                                                         && !reset_val->is_invalid() && !decl_val->has_unknowns()
                                                                                         && !reset_val->has_unknowns()) {
        // The same register bits, whichever of the two is spelled as a negative number.
        decl_val = decl_val->get_mask_op_opt(0, width);
        reset_val = reset_val->get_mask_op_opt(0, width);
      }
      agrees = agrees
               || (part == nullptr && decl_val && reset_val && !decl_val->is_invalid() && !reset_val->is_invalid()
                   && decl_val->eq_op(*reset_val)->is_known_true());
    }
    if (!agrees) {
      emit_unsupported(slang::SourceRange(sym.location, sym.location), "reset-init-mismatch",
                       std::string("register '") + std::string(sym.name) + "' declares the power-on value " + power_on + " but is reset to "
                           + std::string(initial) + "; a register has ONE initial value (its power-on value IS its reset value), so the two must agree",
                       "drop the declaration initializer, or give it the same value as the reset");
      // The reg DOES carry an explicit reset -- that is what clashed -- so keep
      // the `initial-without-reset` warning off the same register: it would
      // report the opposite of the error just emitted.
      reset_attr_syms_.insert(&sym);
      return;
    }
    // Both an initializer and a reset, with the same value: representable (one `initial` pin), but the
    // design says two things about power-on -- a value that holds before any reset and a reset that sets it.
    // Hardware only honors the reset, so flag it once per register.
    const bool companion = std::any_of(drive_sym_.begin(), drive_sym_.end(), [&](const auto& d) { return d.second == &sym; });
    if (!companion && reset_ref != "false" && init_reset_warned_.insert(&sym).second) {
      emit_warning(slang::SourceRange(sym.location, sym.location), "reg-init-and-reset", "unsupported",
                   std::string("register '") + std::string(sym.name) + "' has both a declaration initializer (" + power_on
                       + ") and a reset to the same value; LiveHD keeps it as the reset value only, so nothing defines the register before the reset",
                   "drop the declaration initializer and rely on the reset");
    }
  }
  auto name = reg_net_of(sym);
  struct Reset_target {
    std::string name;
    std::string initial;
    int bits;
    bool is_signed;
  };
  std::vector<Reset_target> targets;
  if (auto it = bit_regs_.find(&sym); it != bit_regs_.end()) {
    auto packed = initial_is_ref ? Dlop::create_integer(0) : Dlop::from_pyrope(initial);
    // A whole-register constant reset must be SLICEABLE per bit; bit >= 0 is
    // already a single-bit value and never touches `packed`.
    if (bit < 0 && !initial_is_ref && (!packed || packed->is_invalid())) {
      emit_unsupported(sym.location, "unsupported-bit-clock-reset", "could not split the reset value across the register bits");
      return;
    }
    for (int64_t lane = 0; lane < static_cast<int64_t>(it->second.size()); ++lane) {
      if (bit >= 0 && bit != lane) {
        continue;
      }
      std::string value;
      if (bit >= 0) {
        value = std::string(initial);
      } else if (initial_is_ref) {
        value = extract_field(std::string(initial), lane, 1);
      } else {
        auto lane_val = packed->get_mask_op_opt(lane, lane + 1);
        if (!lane_val) {
          emit_unsupported(sym.location, "unsupported-bit-clock-reset", "could not split the reset value across the register bits");
          return;
        }
        value = std::string(lane_val->to_pyrope());
      }
      targets.push_back({it->second[lane], value, 1, false});
      proc_bit_reg_writes_.insert(it->second[lane]);
    }
  } else if (auto sit = struct_var_info_.find(&sym); sit != struct_var_info_.end() && reg_syms_.contains(&sym)) {
    // The source reset value is the packed aggregate. Slice it by each leaf's
    // recorded packed offset so every expanded flop gets exactly its bits.
    auto packed = initial_is_ref ? Dlop::create_integer(0) : Dlop::from_pyrope(initial);
    if (!packed || packed->is_invalid()) {
      emit_unsupported(sym.location, "unsupported-aggregate-reset", "could not split the packed-aggregate reset value");
      return;
    }
    for (const auto& f : sit->second.fields) {
      auto lane = initial_is_ref ? extract_field(std::string(initial), f.off, f.bits)
                                 : std::string(packed->get_mask_op_opt(static_cast<int>(f.off), static_cast<int>(f.off) + f.bits)->to_pyrope());
      targets.push_back({absl::StrCat(name, ".", f.name), lane, f.bits, f.is_signed});
    }
  } else if (part != nullptr) {
    targets.push_back({name, std::string(initial), static_cast<int>(part->bits), false});
  } else {
    const auto ti = tinfo(sym.getType());
    targets.push_back({name, std::string(initial), ti.bits, ti.is_signed});
  }

  // Claimed only once the attrs really emit: an aggregate split that bailed out
  // above emitted NO reset, so the reg must still report `initial-without-reset`.
  reset_attr_syms_.insert(&sym);
  auto& ln = *builder_.lnast;
  auto emit_attr = [&](std::string_view target, std::string_view key, std::string_view val, bool val_is_ref) {
    auto idx = builder_.add_child(Lnast_ntype::create_attr_set());
    ln.add_child(idx, Lnast_node::create_ref(target));
    ln.add_child(idx, Lnast_node::create_const(key));
    if (val_is_ref) {
      ln.add_child(idx, Lnast_node::create_ref(val));
    } else {
      ln.add_child(idx, Lnast_node::create_const(val));
    }
  };
  // Native packed-memory initialization can already carry a per-entry reset
  // pattern. Do not overwrite it with the scalar packed reset value, which a
  // memory declaration would broadcast to every entry; the reset wiring still
  // belongs on the aggregate.
  const bool lanes_carry_reset = array_reset_lanes_.contains(&sym) && packed_mem_regs_.contains(&sym);
  for (const auto& target : targets) {
    if (!lanes_carry_reset) {
      if (initial_is_ref) {
        // Attribute references must name a stable net, not a temporary that
        // expression inlining can remove from the emitted Pyrope.
        const auto stem = target.name + "__async_load";
        auto load_name = stem;
        for (int n = 0; used_names_.contains(load_name); ++n) {
          load_name = absl::StrCat(stem, "_", n);
        }
        used_names_.insert(load_name);
        builder_.create_declare_stmts(load_name, "wire", int_max_str(target.bits, target.is_signed), int_min_str(target.bits, target.is_signed));
        builder_.create_assign_stmts(load_name, fit_wrap(target.initial, target.bits, target.is_signed));
        emit_attr(target.name, "initial", load_name, true);
      } else {
        emit_attr(target.name, "initial", target.initial, false);
      }
    }
    emit_attr(target.name, "reset_pin", reset_ref, reset_ref != "false");
    if (reset_ref == "false") {
      continue;  // power-on contents do not create a reset edge or polarity
    }
    emit_attr(target.name, "sync", async ? "false" : "true", false);
    // The polarity the reader RECOGNISED (the guard / edge), always explicit:
    // left unset, tolg's Verilog-origin `_n` naming default would turn an
    // active-high `if (rst_n)` into an active-low reset (LEC false PROVEN).
    emit_attr(target.name, "negreset", edge_pos ? "false" : "true", false);
  }
}

// An asynchronous reset rung that sets EVERY entry of a register memory to a
// constant (the rung loop checked coverage, the single writer and the
// polarity). The memory then carries the reset the way a Pyrope register
// array spells it, `reg m:[N]T:[reset_pin=r, sync=false, negreset=…] = <reset
// contents>`: tolg binds the cell's whole-array reset pin to `r` (async),
// reloads the contents from the declaration initializer and gates every write
// port while the reset is asserted. The declare was emitted before any process
// lowered, so its `nil` initializer is rewritten in place.
//
// Power-on contents from an `initial` block follow the register rule
// (emit_reg_reset_attrs): a memory has ONE initial value, so contents equal to
// the reset contents are kept with the `reg-init-and-reset` warning, and
// different contents are refused (tolg would refuse the pair as well).
void Slang_context::emit_mem_async_reset(const slang::ast::ValueSymbol& sym, const std::map<int64_t, slang::SVInt>& entries, std::string_view reset_ref,
                                         bool edge_pos) {
  const auto& mi = mem_info_.at(&sym);
  const std::string image = packed_mem_contents(entries, mi.size, mi.elem_bits);
  if (auto iit = mem_init_vals_.find(&sym); iit != mem_init_vals_.end() && !iit->second.empty()) {
    const std::string power_on = packed_mem_contents(iit->second, mi.size, mi.elem_bits);
    if (!contents_agree(iit->second, image, mi.size, mi.elem_bits)) {
      emit_unsupported(slang::SourceRange(sym.location, sym.location),
                       "reset-init-mismatch",
                       std::string("memory '") + std::string(sym.name) + "' has the power-on contents " + power_on
                           + " but is asynchronously reset to " + image
                           + "; a memory has ONE initial value (its power-on contents ARE its reset contents), so the two "
                             "must agree",
                       "drop the initial block, or give it the reset contents");
      return;
    }
    if (init_reset_warned_.insert(&sym).second) {
      emit_warning(slang::SourceRange(sym.location, sym.location),
                   "reg-init-and-reset",
                   "unsupported",
                   std::string("memory '") + std::string(sym.name)
                       + "' has both power-on contents and an asynchronous reset to the same contents; LiveHD keeps them "
                         "as the reset contents only, so nothing defines the memory before the reset",
                   "drop the initial block and rely on the reset");
    }
  }

  auto& ln = *builder_.lnast;
  const auto nid = mem_decl_init_.at(&sym);
  const auto first = entries.begin()->second;
  const bool uniform = std::all_of(entries.begin(), entries.end(), [&](const auto& kv) { return exactlyEqual(kv.second, first); });
  set_pending_loc(sym.location);
  if (uniform) {
    ln.set_data(nid, Lnast_node::create_const(const_text(first)));
  } else {
    ln.set_data(nid, Lnast_ntype::create_tuple_add());
    for (const auto& [entry, value] : entries) {  // entries 0..size-1, in order
      ln.add_child(nid, Lnast_node::create_const(const_text(value)));
    }
  }
  const auto name = lname_of(sym);
  auto emit_attr = [&](std::string_view key, const Lnast_node& val) {
    auto idx = builder_.add_child(Lnast_ntype::create_attr_set());
    ln.add_child(idx, Lnast_node::create_ref(name));
    ln.add_child(idx, Lnast_node::create_const(key));
    ln.add_child(idx, val);
  };
  emit_attr("reset_pin", Lnast_node::create_ref(reset_ref));
  emit_attr("sync", Lnast_node::create_const("false"));
  emit_attr("negreset", Lnast_node::create_const(edge_pos ? "false" : "true"));
  clear_pending_loc();
}

// Declare one flop per (signal, depth) for every `$past` in the body. Done
// BEFORE the body is lowered, because the body reads these names.
void Slang_context::declare_past_chains(const slang::ast::Symbol& body) {
  Past_collector pc;
  pc.skip_assertions = options_.ignore_assertions;
  body.visit(pc);
  for (const auto& [sym, deepest] : pc.depth) {
    if (deepest <= 0) {
      continue;  // $past(x, 0) is x itself; no state needed
    }
    auto& chain = past_chain_[sym];
    const auto ti = tinfo(sym->getType());
    for (int k = 1; k <= deepest; ++k) {
      auto nm = unique_suffixed(lname_of(*sym), "__past" + std::to_string(k));
      // No reset value: before k cycles have elapsed there IS no history, and
      // seeding a 0 would assert a value the design never produced. An
      // unconstrained start is the honest model, and it is what makes an
      // obligation over $past refutable only for real reasons.
      builder_.create_declare_stmts(nm, "reg", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
      chain.push_back(nm);
    }
  }
}

// The shift chain, emitted after the body so each stage captures the value its
// source SETTLED to this cycle. Deepest first: Pyrope's body is sequential, so
// assigning `p1 = x` before reading p1 for p2 would shift twice in one cycle.
void Slang_context::emit_past_chain_updates() {
  for (const auto& [sym, chain] : past_chain_) {
    for (size_t k = chain.size(); k-- > 0;) {
      if (k == 0) {
        builder_.create_assign_stmts(chain[0], lname_of(*sym));
      } else {
        builder_.create_assign_stmts(chain[k], chain[k - 1]);
      }
    }
  }
}

// `$past(x, n)` -> the n-th history flop. n == 0 is x itself.
std::string Slang_context::past_ref(const slang::ast::ValueSymbol& sym, int n, slang::SourceRange where) {
  if (n <= 0) {
    return lname_of(sym);
  }
  auto it = past_chain_.find(&sym);
  if (it == past_chain_.end() || static_cast<size_t>(n) > it->second.size()) {
    // The pre-scan and this lookup must agree; a miss means the call was not
    // seen (a shape the collector skipped), so refuse rather than read a flop
    // that nothing drives.
    emit_unsupported(where, "unsupported-past", "$past() here was not resolved to a history register");
    return "0";
  }
  return it->second[n - 1];
}

// A bit of a vector with bit-selected clocks that no clock writes only holds what it has. It takes the clock of
// another bit: without one it would get the implicit clock, a port that the module does not have.
void Slang_context::clock_unwritten_bits() {
  for (const auto* sym : emit_ordered(bit_regs_)) {
    const auto& bits = bit_regs_.at(sym);
    const auto from = std::ranges::find_if(bits, [this](const auto& bit) { return bit_reg_clocks_.contains(bit); });
    if (from == bits.end()) {
      continue;
    }
    const auto [clock, negedge] = bit_reg_clocks_.at(*from);
    for (const auto& bit : bits) {
      if (bit_reg_clocks_.try_emplace(bit, clock, negedge).second) {
        emit_reg_clock(bit, clock, negedge);
      }
    }
  }
}

void Slang_context::emit_reg_clock(const std::string& name, const std::string& clock, bool negedge) {
  const auto attr = [&](std::string_view key, const Lnast_node& value) {
    const auto node = builder_.add_child(Lnast_ntype::create_attr_set());
    builder_.lnast->add_child(node, Lnast_node::create_ref(name));
    builder_.lnast->add_child(node, Lnast_node::create_const(key));
    builder_.lnast->add_child(node, value);
  };
  attr("clock_pin", Lnast_node::create_ref(clock));
  attr("posclk", Lnast_node::create_const(negedge ? "false" : "true"));
}

void Slang_context::finalize_pending_async_resets() {
  for (const auto* sym : emit_ordered(pending_async_resets_)) {
    const auto& pending = pending_async_resets_.at(sym);
    if (pending.invalid || !pending.parts.complete()) {
      emit_unsupported(pending.loc, "unsupported-partial-async-reset",
                       std::string("asynchronous reset slices of '") + std::string(sym->name)
                           + "' must cover the whole packed register exactly once and use one reset control",
                       "combine the slices under one reset, or use --reader yosys-slang");
      continue;
    }
    emit_reg_reset_attrs(*sym, const_text(pending.parts.assemble()), pending.reset_ref, pending.edge_pos);
  }
  for (const auto* sym : emit_ordered(split_state_)) {
    const auto& vs = sym->as<slang::ast::ValueSymbol>();
    for (const auto& part : split_state_.at(sym)) {
      const auto& pending = part.reset;
      if (pending.parts.slices.empty()) {
        continue;
      }
      const auto value = pending.invalid ? std::nullopt : part_reset_value(part, pending.parts);
      if (!value) {
        emit_unsupported(pending.loc, "unsupported-partial-async-reset",
                         absl::StrCat("asynchronous reset slices of '", vs.name, "' must cover every bit its processes with that reset write"),
                         "combine the slices under one reset, or use --reader yosys-slang");
        continue;
      }
      cur_proc_ = part.procs.front();
      emit_reg_reset_attrs(vs, *value, pending.reset_ref, pending.edge_pos);
      cur_proc_ = nullptr;
    }
  }
}

// The reset value of one register of a split variable, if the slices give all
// its bits one. The bits it has but no process writes are 0.
std::optional<std::string> Slang_context::part_reset_value(const State_part& part, const Reset_slices& slices) {
  Bit_ranges given;
  Reset_slices value;
  value.bits = static_cast<uint64_t>(part.bits);
  for (const auto& slice : slices.slices) {
    given.add(slice.lo, slice.lo + slice.width);
    value.slices.push_back({slice.lo - part.lo, slice.width, slice.value});
  }
  if (!given.covers(part.owned)) {
    return std::nullopt;
  }
  Bit_ranges rest;
  rest.add(part.lo, part.lo + part.bits);
  rest.remove(given);
  for (const auto& [lo, hi] : rest.at) {
    value.slices.push_back({lo - part.lo, hi - lo, slang::SVInt(static_cast<slang::bitwidth_t>(hi - lo), 0, false)});
  }
  return const_text(value.assemble());
}

// Extract a single-writer scalar latch's outer transparency guard before it
// becomes data logic. Keep additional data guards in the body. A constant
// reset rung becomes a reset pin, independent of the transparency window.
// Decline ambiguous shapes without emitting anything; normal lowering and the
// writer's Clock-as-data diagnostic remain the fallback.
bool Slang_context::lower_latch_process(const slang::ast::Statement& body) {
  const auto unwrap = [](const slang::ast::Statement* s) {
    for (;;) {
      if (s->kind == StatementKind::Block) {
        const auto& b = s->as<slang::ast::BlockStatement>();
        if (b.blockKind != slang::ast::StatementBlockKind::Sequential) {
          return s;
        }
        s = &b.body;
      } else if (s->kind == StatementKind::List && s->as<slang::ast::StatementList>().list.size() == 1) {
        s = s->as<slang::ast::StatementList>().list.front();
      } else {
        return s;
      }
    }
  };
  struct Gate {
    const slang::ast::ValueSymbol* sym;
    bool high;
  };
  const auto plain_gate = [this](const slang::ast::Expression* e) -> std::optional<Gate> {
    bool high = true;
    for (;;) {
      if (e->kind == ExpressionKind::Conversion) {
        e = &e->as<slang::ast::ConversionExpression>().operand();
      } else if (e->kind == ExpressionKind::UnaryOp) {
        const auto& u = e->as<slang::ast::UnaryExpression>();
        if (u.op != slang::ast::UnaryOperator::LogicalNot && !(u.op == slang::ast::UnaryOperator::BitwiseNot && u.operand().type->getBitWidth() == 1)) {
          return std::nullopt;
        }
        high = !high;
        e = &u.operand();
      } else if (e->kind == ExpressionKind::BinaryOp) {
        const auto& b = e->as<slang::ast::BinaryExpression>();
        if (b.op != slang::ast::BinaryOperator::Equality && b.op != slang::ast::BinaryOperator::Inequality) {
          return std::nullopt;
        }
        const auto value = try_eval_int(b.right());
        const auto* lhs = &b.left();
        while (lhs->kind == ExpressionKind::Conversion) {
          lhs = &lhs->as<slang::ast::ConversionExpression>().operand();
        }
        if (!value || (*value != 0 && *value != 1) || lhs->type->getBitWidth() != 1
            || (*value == 1 && b.left().type->getBitWidth() != 1 && tinfo(*lhs->type).is_signed)) {
          return std::nullopt;
        }
        if ((b.op == slang::ast::BinaryOperator::Equality) == (*value == 0)) {
          high = !high;
        }
        e = &b.left();
      } else {
        break;
      }
    }
    if (e->kind != ExpressionKind::NamedValue || e->type->getBitWidth() != 1 || try_eval_const_net(*e)) {
      return std::nullopt;  // a parameter, or a net that a constant drives, is no signal to connect to a pin
    }
    return Gate{&e->as<slang::ast::NamedValueExpression>().symbol, high};
  };
  const auto* s = unwrap(&body);
  if (s->kind != StatementKind::Conditional) {
    return false;
  }
  const auto* cs = &s->as<slang::ast::ConditionalStatement>();
  if (cs->conditions.size() != 1 || cs->conditions.front().pattern) {
    return false;
  }
  Reset_arm reset;
  std::optional<Gate> reset_gate;
  if (cs->ifFalse != nullptr) {
    reset_gate = plain_gate(cs->conditions.front().expr);
    if (!reset_gate || !harvest_reset_arm(cs->ifTrue, reset, false) || !reset.bit_stores.empty() || !reset.loads.empty()) {
      return false;
    }
    for (const auto& [sym, slices] : reset.partials) {
      const auto* part = state_part(*sym);
      auto value = part != nullptr ? part_reset_value(*part, slices) : slices.complete() ? std::optional(const_text(slices.assemble())) : std::nullopt;
      if (!value) {
        return false;
      }
      reset.stores.emplace_back(sym, std::move(*value));
    }
    if (reset.stores.empty()) {
      return false;
    }
    s = unwrap(cs->ifFalse);
    if (s->kind != StatementKind::Conditional) {
      return false;
    }
    cs = &s->as<slang::ast::ConditionalStatement>();
  }
  if (cs->ifFalse != nullptr || cs->conditions.size() != 1 || cs->conditions.front().pattern) {
    return false;
  }
  std::vector<const slang::ast::Expression*> terms;
  std::function<void(const slang::ast::Expression&)> split = [&](const auto& e) {
    if (e.kind == ExpressionKind::BinaryOp
        && (e.template as<slang::ast::BinaryExpression>().op == slang::ast::BinaryOperator::LogicalAnd
            || (e.template as<slang::ast::BinaryExpression>().op == slang::ast::BinaryOperator::BinaryAnd
                && e.template as<slang::ast::BinaryExpression>().left().type->getBitWidth() == 1
                && e.template as<slang::ast::BinaryExpression>().right().type->getBitWidth() == 1))) {
      const auto& b = e.template as<slang::ast::BinaryExpression>();
      split(b.left());
      split(b.right());
    } else {
      terms.push_back(&e);
    }
  };
  split(*cs->conditions.front().expr);
  std::optional<Gate> gate;
  size_t gate_index = 0;
  for (size_t i = 0; i < terms.size(); ++i) {
    const auto candidate = plain_gate(terms[i]);
    if (!candidate) {
      continue;
    }
    if (!gate || edge_control_syms_.contains(candidate->sym)) {
      gate = candidate;
      gate_index = i;
    }
    if (edge_control_syms_.contains(candidate->sym)) {
      break;
    }
  }
  if (!gate || (!input_syms_.contains(gate->sym) && !is_module_level(*gate->sym))) {
    return false;
  }
  Write_collector wc;
  wc.decided = [this](const slang::ast::ConditionalStatement& branch) { return const_cond_value(branch); };
  wc.decided_case = [this](const slang::ast::CaseStatement& branch) { return known_case_arm(branch); };
  body.visit(wc);
  wc.nonblocking.insert(wc.blocking.begin(), wc.blocking.end());
  absl::erase_if(wc.nonblocking, [this](const auto* sym) { return unread_latches_.contains(sym) || (writes_state(*sym) && state_part(*sym) == nullptr); });
  if (wc.nonblocking.empty()) {
    return false;
  }
  mirror_drive_writes(wc.nonblocking);
  if (std::ranges::any_of(wc.nonblocking, [this](const auto* sym) { return latch_lanes_.contains({sym, cur_proc_}); })) {
    return false;  // each of its latches opens on its own
  }
  for (const auto* sym : wc.nonblocking) {
    const auto& ty = sym->getType().getCanonicalType();
    const auto* part = state_part(*sym);
    const bool one_writer = part != nullptr ? part->latch && part->procs.size() == 1 : latch_writer_count_[sym] == 1;
    const bool has_reset = part != nullptr ? part->has_reset : reset_attr_syms_.contains(sym);
    if (!latch_syms_.contains(sym) || !one_writer || (!ty.isIntegral() && !held_as_bits(*sym)) || struct_var_info_.contains(sym)
        || flat_port_syms_.contains(sym) || has_reset || sym == gate->sym || (reset_gate && sym == reset_gate->sym)) {
      return false;
    }
  }
  if (reset_gate) {
    absl::flat_hash_set<const slang::ast::ValueSymbol*> reset_written;
    for (const auto& [sym, value] : reset.stores) {
      reset_written.insert(sym);
    }
    if (reset_written.size() != wc.nonblocking.size()) {
      return false;
    }
    for (const auto* sym : wc.nonblocking) {
      if (!reset_written.contains(sym)) {
        return false;
      }
    }
    for (const auto& [sym, value] : reset.stores) {
      emit_reg_reset_attrs(*sym, value, lname_of(*reset_gate->sym), reset_gate->high);
    }
  }
  auto& ln = *builder_.lnast;
  for (const auto* sym : emit_ordered(wc.nonblocking)) {
    auto attr = builder_.add_child(Lnast_ntype::create_attr_set());
    ln.add_child(attr, Lnast_node::create_ref(reg_net_of(*sym)));
    ln.add_child(attr, Lnast_node::create_const("enable"));
    ln.add_child(attr, Lnast_node::create_ref(lname_of(*gate->sym)));
    if (!gate->high) {
      attr = builder_.add_child(Lnast_ntype::create_attr_set());
      ln.add_child(attr, Lnast_node::create_ref(reg_net_of(*sym)));
      ln.add_child(attr, Lnast_node::create_const("enable_high"));
      ln.add_child(attr, Lnast_node::create_const("false"));
    }
  }
  std::string remaining;
  for (size_t i = 0; i < terms.size(); ++i) {
    if (i == gate_index) {
      continue;
    }
    auto cond = booleanize(lower_rvalue(*terms[i]));
    remaining = remaining.empty() ? cond : builder_.create_log_and_stmts(remaining, cond);
  }
  if (!remaining.empty()) {
    auto branch = builder_.create_if_stmt(false);
    builder_.add_if_cond(branch, remaining);
    builder_.push_stmts(builder_.add_if_stmts(branch));
  }
  lower_latch_data(cs->ifTrue);
  if (!remaining.empty()) {
    builder_.pop_stmts();
  }
  return true;
}

// A statement without the plain blocks around it.
const slang::ast::Statement& Slang_context::open_statement(const slang::ast::Statement& body) {
  const auto* stmt = &body;
  while (true) {
    if (stmt->kind == StatementKind::List && stmt->as<slang::ast::StatementList>().list.size() == 1) {
      stmt = stmt->as<slang::ast::StatementList>().list.front();
      continue;
    }
    if (stmt->kind != StatementKind::Block) {
      return *stmt;
    }
    const auto& block = stmt->as<slang::ast::BlockStatement>();
    const auto& comp = body_->getCompilation();
    if (block.blockKind != slang::ast::StatementBlockKind::Sequential || !synth_attributes(comp.getAttributes(block), 2).empty()
        || (block.blockSymbol != nullptr && !synth_attributes(comp.getAttributes(*block.blockSymbol), 2).empty())) {
      return *stmt;
    }
    stmt = &block.body;
  }
}

// The `if` without an `else` that is all of what a latch process does.
const slang::ast::ConditionalStatement* Slang_context::latch_gate(const slang::ast::Statement& stmt) {
  const auto* branch = stmt.as_if<slang::ast::ConditionalStatement>();
  return branch != nullptr && branch->ifFalse == nullptr && branch->conditions.size() == 1 && branch->conditions.front().pattern == nullptr
                 && !const_cond_value(*branch)
             ? branch
             : nullptr;
}

// Lower what an open latch loads. When every path writes the same bits, those do
// not hold and the process writes no other: a value of its own collects them,
// because one that starts from the latch's output (what a write to some of the
// bits reads) is a combinational loop.
void Slang_context::lower_latch_data(const slang::ast::Statement& body) {
  const auto* stmt = &open_statement(body);
  if (const auto* branch = latch_gate(*stmt)) {
    const auto cond = booleanize(lower_rvalue(*branch->conditions.front().expr));
    set_pending_loc(branch->sourceRange);
    const auto node = builder_.create_if_stmt(false);
    clear_pending_loc();
    builder_.add_if_cond(node, cond);
    builder_.push_stmts(builder_.add_if_stmts(node));
    lower_latch_data(branch->ifTrue);
    builder_.pop_stmts();
    return;
  }
  const auto drives = statement_bits(*stmt);
  absl::flat_hash_set<const slang::ast::ValueSymbol*> written;
  for (const auto& [sym, bits] : drives) {
    if (latch_syms_.contains(sym) && !bits.written().empty()) {
      written.insert(sym);
    }
  }
  std::vector<const slang::ast::ValueSymbol*> loaded;
  std::vector<const slang::ast::ValueSymbol*> read_back;
  std::vector<const slang::ast::ValueSymbol*> split_up;
  for (const auto* sym : emit_ordered(written)) {
    const auto& bits = drives.at(sym);
    const auto all = bits.written();
    const auto ti = tinfo(sym->getType());
    const auto* part = state_part(*sym);
    auto read = bits.reads;
    read.add(bits.scans);
    if (latch_lanes_.contains({sym, cur_proc_})) {
      if (blocking_values_.contains(sym)) {
        continue;
      }
      const auto declare = [&](std::string_view suffix, const std::string& start) {
        auto value = suffixed_ref_of(lname_of(*sym), suffix);
        builder_.create_declare_stmts(value, "mut", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
        builder_.create_assign_stmts(value, start);
        return value;
      };
      Latch_writes writes{.load = declare("__load", "0"), .open = declare("__open", "0")};
      // A read of the variable sees what the latches have, under what was written before it.
      const bool is_read = !read.empty() || bits.looks_back;
      blocking_values_.emplace(sym, is_read ? declare("__current", lname_of(*sym)) : std::exchange(writes.load, {}));
      latch_writes_.emplace(sym, std::move(writes));
      split_up.push_back(sym);
      continue;
    }
    // Another bit of an unsplit latch keeps its power-on value.
    const bool contents = part == nullptr && !all.covers(0, ti.bits) && (reg_init_vals_.contains(sym) || mem_init_vals_.contains(sym));
    if ((part == nullptr ? writes_state(*sym) : !part->latch) || blocking_values_.contains(sym) || (!sym->getType().isIntegral() && !held_as_bits(*sym))
        || struct_var_info_.contains(sym) || flat_port_syms_.contains(sym)) {
      continue;
    }
    absl::flat_hash_set<const slang::ast::ValueSymbol*> targets{sym};
    mirror_drive_writes(targets);
    if (!bits.always.covers(all) || read.overlaps(all) || contents || !all.covers(drive_bits(*cur_proc_, *sym).written())) {
      // A read that follows a write sees what it stored, not what the latch has at the end. So does a write that has to
      // fit the whole value again.
      const bool refits = !bits.moving.empty() || (ti.is_signed && bits.edges.size() > 2);
      if (refits && bits.delayed && read.overlaps(all)) {
        emit_unsupported(sym->location, "latch-partial-write",
                         absl::StrCat("the latch '", sym->name, "' is read and written in parts with '<=', on paths that are not known"), "write it with '='");
        continue;
      }
      for (const auto* target : bits.looks_back || refits ? emit_ordered(targets) : std::vector<const slang::ast::ValueSymbol*>{}) {
        const auto type = tinfo(target->getType());
        const auto value = suffixed_ref_of(lname_of(*target), "__current");
        builder_.create_declare_stmts(value, "mut", int_max_str(type.bits, type.is_signed), int_min_str(type.bits, type.is_signed));
        builder_.create_assign_stmts(value, lname_of(*target));
        blocking_values_.emplace(target, value);
        read_back_latches_.insert(target);
        read_back.push_back(target);
      }
      continue;
    }
    for (const auto* target : emit_ordered(targets)) {
      const auto type = tinfo(target->getType());
      // What it reads of the variable is written by others.
      std::vector<Placed_bits> pieces;
      for (const auto& [lo, hi] : read.at) {
        pieces.push_back({lo, hi, extract_field(to_pattern(lname_of(*target), type.bits, type.is_signed), lo, static_cast<int>(hi - lo))});
      }
      const auto start = join_bits(std::move(pieces), type.bits, [](int64_t, int64_t) { return std::string{"0"}; });
      const auto value = suffixed_ref_of(lname_of(*target), "__open");
      builder_.create_declare_stmts(value, "mut", int_max_str(type.bits, type.is_signed), int_min_str(type.bits, type.is_signed));
      builder_.create_assign_stmts(value, read.empty() ? start : fit_wrap(start, type.bits, type.is_signed));
      blocking_values_.emplace(target, value);
      loaded.push_back(target);
    }
  }
  lower_statement(*stmt);
  for (const auto* sym : loaded) {
    store_latch(*sym);
    blocking_values_.erase(sym);
  }
  store_due_latches();
  for (const auto* sym : split_up) {
    const auto writes = latch_writes_.at(sym);
    const auto value = writes.load.empty() ? blocking_values_.at(sym) : writes.load;
    latch_writes_.erase(sym);
    blocking_values_.erase(sym);
    const auto& bits = drives.at(sym);
    const auto store = [&](const State_part& part) {
      const bool always = bits.always.covers(part.lo, part.lo + part.bits);
      if (!always) {
        const auto opens = booleanize(extract_field(writes.open, part.lo, 1));
        const auto branch = builder_.create_if_stmt(false);
        builder_.add_if_cond(branch, opens);
        builder_.push_stmts(builder_.add_if_stmts(branch));
      }
      builder_.create_assign_stmts(part.net, extract_field(value, part.lo, static_cast<int>(part.bits)));
      if (!always) {
        builder_.pop_stmts();
      }
    };
    const auto& parts = split_state_.at(sym);
    store(*state_part(*sym));
    for (const auto other : latch_lanes_.at({sym, cur_proc_})) {
      store(parts[static_cast<size_t>(other)]);
    }
  }
  for (const auto* sym : read_back) {
    blocking_values_.erase(sym);
    read_back_latches_.erase(sym);
  }
}

void Slang_context::store_latch(const slang::ast::Symbol& sym) {
  auto value = blocking_values_.at(&sym);
  if (const auto* part = state_part(sym)) {
    value = extract_field(value, part->lo, static_cast<int>(part->bits));
  }
  builder_.create_assign_stmts(reg_net_of(sym), value);
}

void Slang_context::store_due_latches() {
  for (const auto* sym : emit_ordered(latches_due_)) {
    store_latch(*sym);
  }
  latches_due_.clear();
}

void Slang_context::lower_comb_process(const slang::ast::Statement& body) {
  proc_kind_ = Proc_kind::comb;
  if (!latch_procs_.contains(cur_proc_)) {
    lower_statement(body);
  } else if (!lower_latch_process(body)) {
    lower_latch_data(body);
  }
  proc_kind_ = Proc_kind::none;
}

// A COMPILE-TIME selection of one clock out of a bus of clocks is not a derived
// clock: `wire [0:2] clks = {clk & en2, clk & en1, clk & en0}` followed by
// `always @(negedge clks[2-bw])` (a generate loop, a constant index) just PICKS
// which of the existing clocks a register uses, and a per-lane gate written as a
// vector AND (`{en2, en1, en0} & {3{clk}}`) distributes over that bit. Resolve
// the pick here, in the reader, so the register is clocked by the lane's own
// `clk & en` exactly as if it had been written as a scalar `always @(negedge
// gclk0)`: the emitted LNAST then carries the plain gate, which the idiom check
// and the Pyrope writer both already recognize. A runtime index, a mux or any
// other logic on the bus is a real derived clock and stays unresolved ("").
std::string Slang_context::lower_clock_bus_lane(const slang::ast::Expression& expr, int64_t bit, int depth) {
  if (depth > 8 || bit < 0 || !expr.type->isIntegral() || bit >= static_cast<int64_t>(expr.type->getBitWidth())) {
    return {};
  }
  switch (expr.kind) {
    case ExpressionKind::Conversion: {
      const auto& op = expr.as<slang::ast::ConversionExpression>().operand();
      // A widening conversion keeps the low bits; bits above the operand are
      // extension, which is no clock.
      return op.type->isIntegral() && bit < static_cast<int64_t>(op.type->getBitWidth()) ? lower_clock_bus_lane(op, bit, depth + 1) : std::string{};
    }
    case ExpressionKind::Concatenation: {
      int64_t off = 0;  // LSB-first walk: operands are written MSB-first
      const auto ops = expr.as<slang::ast::ConcatenationExpression>().operands();
      for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        const auto w = static_cast<int64_t>((*it)->type->getBitWidth());
        if (bit < off + w) {
          return lower_clock_bus_lane(**it, bit - off, depth + 1);
        }
        off += w;
      }
      return {};
    }
    case ExpressionKind::Replication: {
      const auto& inner = expr.as<slang::ast::ReplicationExpression>().concat();
      const auto w = static_cast<int64_t>(inner.type->getBitWidth());
      return w > 0 ? lower_clock_bus_lane(inner, bit % w, depth + 1) : std::string{};
    }
    case ExpressionKind::BinaryOp: {
      const auto& b = expr.as<slang::ast::BinaryExpression>();
      if (b.op != slang::ast::BinaryOperator::BinaryAnd) {
        break;
      }
      const auto l = lower_clock_bus_lane(b.left(), bit, depth + 1);
      const auto r = lower_clock_bus_lane(b.right(), bit, depth + 1);
      return l.empty() || r.empty() ? std::string{} : builder_.create_bit_and_stmts(l, r);
    }
    case ExpressionKind::NamedValue: {
      const auto& sym = expr.as<slang::ast::NamedValueExpression>().symbol;
      if (expr.type->getBitWidth() == 1) {
        break;  // a scalar clock: the plain read below
      }
      // A bus NET with ONE whole driver (initializer or `assign`): look through it.
      // A variable's initializer is only a power-on value, never a driver.
      if (sym.kind != slang::ast::SymbolKind::Net) {
        return {};
      }
      if (const auto census = net_driver_census(sym, net_census_cache_); census.whole == 1 && !census.part) {
        if (const auto* driver = whole_net_driver(sym)) {
          return lower_clock_bus_lane(*driver, bit, depth + 1);
        }
      }
      return {};
    }
    default: break;
  }
  // A one-bit leaf: the clock expression itself (`clk & en`, a port, a gate wire).
  return expr.type->getBitWidth() == 1 ? lower_rvalue(expr) : std::string{};
}

void Slang_context::lower_ff_process(const slang::ast::SignalEventControl& clock, const slang::ast::Statement& body,
                                     std::vector<const slang::ast::Statement*>& prologue, const std::vector<std::string>& inactive_async_guards) {
  proc_kind_ = Proc_kind::seq;

  // Identify the clock signal; tolg reuses a declared 1-bit INPUT named
  // `clk`/`clock` implicitly. A LOCAL net with either spelling is still an
  // explicit clock: omitting its clock_pin attr makes tolg mint a new module
  // input named `clock` and silently disconnects the local driver.
  // Other signals/edges ride per-reg attrs after the body (clock_pin / posclk),
  // keyed on the regs this process writes.
  const slang::ast::Expression* clock_expr = &clock.expr;
  while (clock_expr->kind == ExpressionKind::Conversion) {
    clock_expr = &clock_expr->as<slang::ast::ConversionExpression>().operand();
  }
  const slang::ast::ValueSymbol* clk_sym = nullptr;
  std::string clock_ref;
  bool selected_clock = false;
  if (clock_expr->kind == ExpressionKind::NamedValue) {
    clk_sym = &clock_expr->as<slang::ast::NamedValueExpression>().symbol;
    clock_ref = lname_of(*clk_sym);
  } else if (clock_expr->kind == ExpressionKind::ElementSelect && clock_expr->type->getBitWidth() == 1) {
    const auto& select = clock_expr->as<slang::ast::ElementSelectExpression>();
    // Refuse dynamic event selectors rather than guessing a clock domain.
    if (select.value().kind == ExpressionKind::NamedValue && try_eval_int(select.selector())) {
      Packed_lv lv;
      if (resolve_packed_lvalue(*clock_expr, lv) && lv.dyn_off.empty() && lv.const_off >= 0
          && lv.const_off < static_cast<int64_t>(lv.base->getType().getBitWidth())) {
        clk_sym = lv.base;
        selected_clock = true;
        auto& refs = clock_bits_[clk_sym];
        auto it = refs.find(lv.const_off);
        if (it == refs.end()) {
          auto name = unique_suffixed(lname_of(*clk_sym), absl::StrCat("__clock_bit", lv.const_off));
          builder_.create_declare_stmts(name, "wire", "1", "0");
          // A compile-time pick of one clock of a bus resolves to that clock's own
          // gate (lower_clock_bus_lane); anything else reads the selected bit.
          auto lane = select.value().kind == ExpressionKind::NamedValue ? lower_clock_bus_lane(select.value(), lv.const_off, 0) : std::string{};
          builder_.create_assign_stmts(name, lane.empty() ? lower_rvalue(*clock_expr) : lane);
          it = refs.emplace(lv.const_off, std::move(name)).first;
        }
        clock_ref = it->second;
      }
    }
  }
  if (clk_sym == nullptr) {
    emit_unsupported(clock.sourceRange, "unsupported-clock", "the clock must be a plain signal or a constant packed bit-select");
    proc_kind_ = Proc_kind::none;
    return;
  }
  const bool negedge = clock.edge == slang::ast::EdgeKind::NegEdge;
  // The implicit clock is the module's ONE clock-candidate input (a 1-bit `clk`
  // or `clock`; user ruling 2026-09-27 (10)). With both declared it is
  // ambiguous, so every process names its clock explicitly.
  const bool implicit_clk
      = !selected_clock && !negedge && input_syms_.contains(clk_sym) && (clk_sym->name == "clk" || clk_sym->name == "clock") && clock_candidate_inputs_ <= 1;

  Write_collector wc;
  wc.skip_loop_controls = true;
  wc.private_counters = &elaboration_counters_;
  wc.decided = [this](const slang::ast::ConditionalStatement& branch) { return const_cond_value(branch); };
  wc.decided_case = [this](const slang::ast::CaseStatement& branch) { return known_case_arm(branch); };
  std::vector<const slang::ast::ImmediateAssertionStatement*> assertions;
  if (!options_.ignore_assertions) {
    wc.assertions = &assertions;
  }
  body.visit(wc);

  // Every symbol this process writes, either style. Built once: the bit-clock
  // screen, the memory clock markers and the per-reg clock attrs all need it.
  mirror_drive_writes(wc.blocking);
  wc.nonblocking.insert(wc.blocking.begin(), wc.blocking.end());
  mirror_drive_writes(wc.nonblocking);
  // The body holds nothing of a register that only the peeled reset arm writes: without its clock it took the
  // implicit one.
  absl::flat_hash_set<const slang::ast::ValueSymbol*> clocked;
  for (const auto& entry : proc_reset_regs_) {
    clocked.insert(entry.first);
  }
  mirror_drive_writes(clocked);
  clocked.insert(wc.nonblocking.begin(), wc.nonblocking.end());

  if (selected_clock) {
    for (const auto* sym : clocked) {
      const auto reset = proc_reset_regs_.find(sym);
      if (reset != proc_reset_regs_.end() && !reset->second && !wc.nonblocking.contains(sym)) {
        continue;  // only an asynchronous reset writes it: the clock never does
      }
      const auto& type = sym->getType().getCanonicalType();
      if (type.isStruct() || type.isUnion() || flat_port_syms_.contains(sym)) {
        emit_unsupported(sym->location, "unsupported-bit-clock-aggregate", "bit-selected clocks on aggregate state require scalar destinations");
        proc_kind_ = Proc_kind::none;
        return;
      }
    }
  }

  // A memory can be written by several processes. Preserve the process
  // clock at each group of stores; a global array attribute cannot express it.
  for (const auto* sym : emit_ordered(wc.nonblocking)) {
    // Mirror of the clock_pin guard below: a FLATTENED unpacked-array port is a
    // scalar flop in the emitted Pyrope, so it must NOT receive the Memory-only
    // `__store_clock_pin` / `__store_posclk` markers -- upass.attributes
    // deliberately does not propagate those to a Flop, so writing them here is
    // what left the register clockless.
    if (!reg_syms_.contains(sym) || (!is_memory_array(*sym) && !port_clock_regs_.contains(sym))) {
      continue;
    }
    auto& ln = *builder_.lnast;
    const auto name = reg_net_of(*sym);
    std::vector<std::string> targets;
    if (auto mit = mem_info_.find(sym); mit != mem_info_.end() && mit->second.is_tuple) {
      for (const auto& field : mit->second.fields) {
        targets.push_back(absl::StrCat(name, ".", field.name));
      }
    } else {
      targets.push_back(name);
    }
    for (const auto& target : targets) {
      auto attr = builder_.add_child(Lnast_ntype::create_attr_set());
      ln.add_child(attr, Lnast_node::create_ref(target));
      ln.add_child(attr, Lnast_node::create_const("__store_clock_pin"));
      ln.add_child(attr, Lnast_node::create_ref(clock_ref));
      attr = builder_.add_child(Lnast_ntype::create_attr_set());
      ln.add_child(attr, Lnast_node::create_ref(target));
      ln.add_child(attr, Lnast_node::create_const("__store_posclk"));
      ln.add_child(attr, Lnast_node::create_const(negedge ? "false" : "true"));
    }
  }

  for (const auto* sym : wc.blocking) {
    if (bit_regs_.contains(sym)) {
      emit_unsupported(sym->location, "blocking-bit-clock-register", "independently clocked vector bits require nonblocking assignments");
      proc_kind_ = Proc_kind::none;
      return;
    }
  }

  // Blocking writes update a process-local current value immediately. Commit
  // it to the register only after the process, so other processes still see Q.
  for (const auto* sym : emit_ordered(wc.blocking)) {
    const auto& sct = sym->getType().getCanonicalType();
    if (!reg_syms_.contains(sym)) {
      continue;
    }
    if (is_memory_array(*sym)) {
      // declare_unpacked REFUSES an array it cannot linearize (a non-integral
      // element, a queue/dynamic/associative array) and leaves no Mem_info
      // behind, so `.at()` here would throw instead of diagnosing.
      const auto mit = mem_info_.find(sym);
      if (mit == mem_info_.end()) {
        emit_unsupported(sym->location, "blocking-ff-array", "blocking writes require a linearizable array");
        continue;
      }
      const auto mi = mit->second;
      if (array_writer_count_[sym] > 1) {
        emit_unsupported(sym->location, "blocking-array-multiple-writers", "a blocking array must have a single writer process");
        continue;
      }
      if (mi.is_tuple) {
        emit_unsupported(sym->location, "blocking-ff-array", "blocking struct-array writes require per-field forwarding");
        continue;
      }
      // Keep the persistent array's identity and old-value read semantics.
      // A combinational array snapshot supplies statement-ordered forwarding
      // ONLY within this process. Commit its final value once after the body.
      auto value = fresh_local("array_current");
      auto& ln = *builder_.lnast;
      auto decl = builder_.add_child(Lnast_ntype::create_declare());
      ln.add_child(decl, Lnast_node::create_ref(value));
      auto type = ln.add_child(decl, Lnast_ntype::create_comp_type_array());
      emit_prim_type_int(type, mi.elem_bits, mi.elem_signed);
      ln.add_child(type, Lnast_node::create_const(absl::StrCat("[", mi.size, "]")));
      ln.add_child(decl, Lnast_node::create_const("mut"));
      builder_.create_assign_stmts(value, reg_net_of(*sym));
      blocking_values_.emplace(sym, value);
      continue;
    }
    if (!sct.isIntegral() && !flat_port_syms_.contains(sym) && !held_as_bits(*sym)) {
      emit_unsupported(sym->location, "blocking-ff-array", "blocking state must have integral elements");
      continue;
    }
    // A named variable, not a temporary: SSA merges the writes of an `if` arm
    // with what follows them only for a variable.
    const auto type = tinfo(sym->getType());
    const auto value = suffixed_ref_of(lname_of(*sym), "__current");
    builder_.create_declare_stmts(value, "mut", int_max_str(type.bits, type.is_signed), int_min_str(type.bits, type.is_signed));
    const auto state = lname_of(*sym);  // for a split variable, the value of all its bits
    builder_.create_assign_stmts(value, packed_mem_regs_.contains(sym) ? builder_.create_get_mask_stmts(state, "0", std::to_string(type.bits)) : state);
    blocking_values_.emplace(sym, value);
  }

  // A design assert has continuous semantics in Pyrope. Sample the
  // guarded SV failure on its actual edge, before nonblocking writes
  // commit. A zero power-on value means no check has fired yet. `lhd sim`
  // knows the register by its name (assert_sample_stem in graph/node_util.hpp).
  std::vector<std::pair<std::string, std::string>> sampled_asserts;
  for (const auto* assertion : assertions) {
    const auto failure = fresh_local("assert_failed");
    const auto sampled = fresh_local("assert_sample");
    builder_.create_declare_stmts(failure, "mut", "1", "0");
    builder_.create_assign_stmts(failure, "0");
    builder_.create_declare_stmts(sampled, "reg", "1", "0");
    const auto attr = [&](std::string_view name, const Lnast_node& value) {
      auto n = builder_.add_child(Lnast_ntype::create_attr_set());
      builder_.add_child(n, Lnast_node::create_ref(sampled));
      builder_.add_child(n, Lnast_node::create_const(name));
      builder_.add_child(n, value);
    };
    attr("initial", Lnast_node::create_const("0"));
    attr("reset_pin", Lnast_node::create_const("false"));
    attr("clock_pin", Lnast_node::create_ref(clock_ref));
    if (negedge) {
      attr("posclk", Lnast_node::create_const("false"));
    }
    set_pending_loc(assertion->sourceRange);
    const auto passed = booleanize(builder_.create_bit_not_stmts(sampled, 1));
    const auto check = builder_.add_child(Lnast_ntype::create_cassert());
    builder_.add_value_child_pub(check, passed);
    clear_pending_loc();
    edge_assert_fail_.emplace(assertion, failure);
    sampled_asserts.emplace_back(sampled, failure);
  }

  for (const auto* stmt : prologue) {
    lower_statement(*stmt);
  }

  // Preserve the enclosing async-reset process arm for registers which do not
  // themselves carry a reset value. Each nested condition is one peeled rung;
  // the clocked body runs only when all asynchronous resets are inactive.
  for (const auto& guard : inactive_async_guards) {
    auto if_nid = builder_.create_if_stmt(false);
    builder_.add_if_cond(if_nid, guard);
    builder_.push_stmts(builder_.add_if_stmts(if_nid));
  }
  lower_statement(body);
  for (size_t i = 0; i < inactive_async_guards.size(); ++i) {
    builder_.pop_stmts();
  }

  for (const auto* sym : emit_ordered(wc.blocking)) {
    if (auto it = blocking_values_.find(sym); it != blocking_values_.end()) {
      commit_written_bits(*sym, it->second);
    }
  }
  for (const auto& [sample, failure] : sampled_asserts) {
    builder_.create_assign_stmts(sample, failure);
  }
  edge_assert_fail_.clear();
  blocking_values_.clear();
  // Only bits actually written by THIS process get its clock. Sorting keeps
  // the emitted LNAST independent of hash iteration order.
  std::vector<std::string> written_bits(proc_bit_reg_writes_.begin(), proc_bit_reg_writes_.end());
  std::sort(written_bits.begin(), written_bits.end());
  for (const auto& target : written_bits) {
    auto [it, inserted] = bit_reg_clocks_.try_emplace(target, clock_ref, negedge);
    if (!inserted) {
      if (it->second != std::make_pair(clock_ref, negedge)) {
        emit_unsupported(clock.sourceRange, "overlapping-bit-clocks", "the same register bit is written from different clocks");
      }
      continue;  // the bit already carries this exact clock: do not re-emit the attrs
    }
    emit_reg_clock(target, clock_ref, negedge);
  }
  if (!implicit_clk) {
    auto& ln = *builder_.lnast;
    // Emit the clock_pin / posclk attr_set nodes in a stable source order:
    // `clocked` is a pointer-keyed flat_hash_set with run-to-run-varying
    // iteration order, and this loop appends IR.
    for (const auto* sym : emit_ordered(clocked)) {
      // Key on the LOWERING, not the Verilog TYPE. An unpacked-array PORT that
      // declare_unpacked flattened to a scalar `reg …:uN` (it is in
      // flat_port_syms_) is a FLOP, not a memory, so it needs `clock_pin=`
      // like any other scalar reg. Testing isUnpackedArray alone skipped it
      // here AND the complementary test below routed it to the Memory-only
      // `__store_clock_pin`, so it ended up with NO clock at all: measured on
      // minion's vpu_trans `id_trans_scoreboard_o:u96`, which reached
      // pass.opentimer as 96 bit-blasted flops with an unconnected CLK and
      // failed synthesis after ~4 hours.
      if (bit_regs_.contains(sym) || !reg_syms_.contains(sym) || is_memory_array(*sym) || port_clock_regs_.contains(sym)
          || (writes_state(*sym) && state_part(*sym) == nullptr)) {
        continue;
      }
      auto name = reg_net_of(*sym);
      // A TUPLE memory is split by upass.detuple into per-field memories
      // (`mem.field:[N]`), and detuple does not split attr_set — an attr on
      // the BASE name is silently dropped, leaving the per-field memories on
      // the implicit `clock` input (intpipe_csr_msgs' msg_port_conf.* ran on
      // a phantom auto-created `clock` instead of clk_wr_i, on BOTH flows).
      // Emit the clock attrs per FIELD, the same routing as the fwd=0 attr.
      std::vector<std::string> targets;
      if (auto mit = mem_info_.find(sym); mit != mem_info_.end() && mit->second.is_tuple) {
        for (const auto& f : mit->second.fields) {
          targets.push_back(absl::StrCat(name, ".", f.name));
        }
      } else if (auto sit = struct_var_info_.find(sym); sit != struct_var_info_.end() && reg_syms_.contains(sym)) {
        for (const auto& f : sit->second.fields) {
          targets.push_back(absl::StrCat(name, ".", f.name));
        }
      } else {
        targets.push_back(name);
      }
      for (const auto& tgt : targets) {
        auto idx = builder_.add_child(Lnast_ntype::create_attr_set());
        ln.add_child(idx, Lnast_node::create_ref(tgt));
        ln.add_child(idx, Lnast_node::create_const("clock_pin"));
        ln.add_child(idx, Lnast_node::create_ref(clock_ref));
        if (negedge) {
          auto neg_idx = builder_.add_child(Lnast_ntype::create_attr_set());
          ln.add_child(neg_idx, Lnast_node::create_ref(tgt));
          ln.add_child(neg_idx, Lnast_node::create_const("posclk"));
          ln.add_child(neg_idx, Lnast_node::create_const("false"));
        }
      }
    }
  }

  proc_kind_ = Proc_kind::none;
}

// The source spelling of ONE element of an arrayed instantiation.
//
// slang expands `foo u[3:0](...)` into four NAMELESS InstanceSymbols inside an
// InstanceArray scope, so without this every element would fall back to an
// anonymous LNAST temp and the Sub would lose the name the RTL gave it (four
// instances that all report the same empty hierarchy component). Rebuilds
// `u_3`, `u_2`, `u_1`, `u_0` -- the declared index, not slang's zero-based
// element position, which is what every other tool prints -- and nests
// outermost dimension first for `u[1:0][3:0]`. Returns "" when the symbol is
// not an array element at all.
static std::string slang_array_element_name(const slang::ast::Symbol& sym) {
  std::vector<std::string> idx;
  const slang::ast::Symbol* cur = &sym;
  const slang::ast::Scope* scope = cur->getParentScope();
  while (scope != nullptr && scope->asSymbol().kind == slang::ast::SymbolKind::InstanceArray) {
    const auto& arr = scope->asSymbol().as<slang::ast::InstanceArraySymbol>();
    size_t pos = 0;
    while (pos < arr.elements.size() && arr.elements[pos] != cur) {
      ++pos;
    }
    if (pos == arr.elements.size()) {
      return {};  // not actually one of this array's elements — leave it unnamed
    }
    idx.emplace_back(std::to_string(static_cast<int32_t>(pos) + arr.range.lower()));
    cur = &scope->asSymbol();
    scope = cur->getParentScope();
  }
  if (idx.empty()) {
    return {};
  }
  std::string name(cur->name);  // the OUTERMOST array carries the declared name
  for (auto it = idx.rbegin(); it != idx.rend(); ++it) {
    absl::StrAppend(&name, "_", *it);
  }
  return name;
}

// A definition that came from the synth.liberty RAM declarations slang_driver.cpp
// injects (buffer named by a line directive, hence getFileName not the raw name).
bool is_liberty_interface_definition(const slang::SourceManager* sm, const slang::ast::DefinitionSymbol& def) {
  return sm != nullptr && def.location.valid() && sm->getFileName(def.location) == "<liberty-memory-interfaces>";
}

// A design-source module/interface/program named `name`, other than `def`'s own
// tree: the first root-level declaration found, or nullptr.
static const slang::syntax::ModuleDeclarationSyntax* other_root_declaration(const slang::ast::Compilation& comp, const slang::ast::DefinitionSymbol& def,
                                                                            std::string_view name) {
  for (const auto& tree : comp.getSyntaxTrees()) {
    if (tree.get() == def.syntaxTree || tree->root().kind != slang::syntax::SyntaxKind::CompilationUnit) {
      continue;
    }
    for (const auto* member : tree->root().as<slang::syntax::CompilationUnitSyntax>().members) {
      if (slang::syntax::ModuleDeclarationSyntax::isKind(member->kind)) {
        const auto& decl = member->as<slang::syntax::ModuleDeclarationSyntax>();
        if (decl.header->name.valueText() == name) {
          return &decl;
        }
      }
    }
  }
  return nullptr;
}

// ── hierarchical reads into a child instance ─────────────────────────────────
// Each module lowers on its own, so a parent's `c.q` has no net to read: it
// used to resolve to a never-driven name, i.e. a silent constant. Instead the
// child exports the signal as an extra output (`xmr__<path>`), every module on
// the way passes it up, and the parent reads the bound wire.

// Module instances crossed from `from` down to `sym`, outermost first. Empty:
// sym is local, a package member or an interface signal. nullopt: sym is not
// below `from` (an upward or sibling reference).
std::optional<std::vector<const slang::ast::InstanceSymbol*>> Slang_context::xmr_hops(const slang::ast::ValueSymbol& sym,
                                                                                      const slang::ast::InstanceBodySymbol& from) const {
  std::vector<const slang::ast::InstanceSymbol*> hops;
  const slang::ast::Scope* scope = sym.getParentScope();
  while (scope != nullptr) {
    const auto& s = scope->asSymbol();
    if (&s == &from) {
      std::reverse(hops.begin(), hops.end());
      return hops;
    }
    if (s.kind == SymbolKind::InstanceBody) {
      const auto* inst = s.as<slang::ast::InstanceBodySymbol>().parentInstance;
      if (inst == nullptr || !inst->isModule()) {
        return hops.empty() ? std::optional(hops) : std::nullopt;
      }
      hops.push_back(inst);
      scope = inst->getParentScope();
      continue;
    }
    scope = s.getParentScope();
  }
  return hops.empty() ? std::optional(hops) : std::nullopt;
}

void Slang_context::scan_hier_refs(const slang::ast::RootSymbol& root) {
  struct Scan : slang::ast::ASTVisitor<Scan, slang::ast::VisitFlags::AllCanonical> {
    Slang_context& ctx;
    const slang::ast::InstanceBodySymbol* body = nullptr;
    explicit Scan(Slang_context& c) : ctx(c) {}
    void handle(const slang::ast::InstanceBodySymbol& b) {
      if (b.flags.has(slang::ast::InstanceFlags::Uninstantiated)) {
        return;
      }
      auto* outer = std::exchange(body, &b);
      visitDefault(b);
      body = outer;
    }
    void add(const slang::ast::ValueSymbol& leaf, const std::vector<const slang::ast::InstanceSymbol*>& hops, std::string_view suffix) {
      for (const auto* inst : hops) {
        auto& rels = ctx.xmr_exports_[lowering_body(*inst)];
        auto rel = xmr_rel(leaf, *inst) + std::string(suffix);
        if (std::find(rels.begin(), rels.end(), rel) == rels.end()) {
          rels.push_back(std::move(rel));
        }
      }
    }
    void handle(const slang::ast::HierarchicalValueExpression& e) {
      if (body != nullptr && is_xmr_kind(e.symbol)) {
        if (auto hops = ctx.xmr_hops(e.symbol, *body)) {
          add(e.symbol, *hops, "");
        }
      }
      visitDefault(e);
    }
    void handle(const slang::ast::ElementSelectExpression& es) {
      if (body != nullptr) {
        if (auto el = xmr_element_of(es, body->asSymbol())) {
          if (auto hops = ctx.xmr_hops(*el->sym, *body); hops && !hops->empty()) {
            add(*el->sym, *hops, el->suffix());
            return;
          }
        }
      }
      visitDefault(es);
    }
  };
  Scan scan(*this);
  root.visit(scan);
}

std::string Slang_context::Xmr_element::suffix() const {
  std::string out;
  for (const auto k : idx) {
    absl::StrAppend(&out, "[", k, "]");
  }
  return out;
}

std::optional<Slang_context::Xmr_element> Slang_context::xmr_element_of(const slang::ast::Expression& expr, const slang::ast::Symbol& scope) {
  std::vector<const slang::ast::Expression*> sels;
  const slang::ast::Expression* e = &expr;
  while (e->kind == ExpressionKind::ElementSelect) {
    const auto& es = e->as<slang::ast::ElementSelectExpression>();
    if (!es.value().type->getCanonicalType().isUnpackedArray()) {
      return std::nullopt;
    }
    sels.push_back(&es.selector());
    e = &es.value();
  }
  if (sels.empty() || e->kind != ExpressionKind::HierarchicalValue || !expr.type->isIntegral()) {
    return std::nullopt;
  }
  const auto& sym = e->as<slang::ast::HierarchicalValueExpression>().symbol;
  if (!is_xmr_kind(sym)) {
    return std::nullopt;
  }
  Xmr_element el{&sym, {}, expr.type};
  slang::ast::EvalContext ec(scope);
  for (auto it = sels.rbegin(); it != sels.rend(); ++it) {
    const auto cv = (*it)->eval(ec);
    if (cv.bad() || !cv.isInteger() || cv.integer().hasUnknown()) {
      return std::nullopt;
    }
    const auto k = cv.integer().as<int64_t>();
    if (!k) {
      return std::nullopt;
    }
    el.idx.push_back(*k);
  }
  return el;
}

const slang::ast::ValueSymbol* Slang_context::xmr_resolve(const slang::ast::InstanceBodySymbol& body, const std::string& rel) {
  auto [it, fresh] = xmr_index_.try_emplace(&body);
  if (fresh) {
    auto& index = it->second;
    const auto pre = body.parentInstance->getHierarchicalPath().size() + 1;
    std::function<void(const slang::ast::Scope&)> walk = [&](const slang::ast::Scope& sc) {
      for (const auto& m : sc.members()) {
        if (is_xmr_kind(m)) {
          index.emplace(m.getHierarchicalPath().substr(pre), &m.as<slang::ast::ValueSymbol>());
        } else if (const auto* inst = m.as_if<slang::ast::InstanceSymbol>(); inst && inst->isModule()) {
          walk(inst->body);
        } else if (const auto* arr = m.as_if<slang::ast::InstanceArraySymbol>()) {
          walk(*arr);
        } else if (const auto* blk = m.as_if<slang::ast::GenerateBlockSymbol>(); blk && !blk->isUninstantiated) {
          walk(*blk);
        } else if (const auto* blks = m.as_if<slang::ast::GenerateBlockArraySymbol>()) {
          for (const auto* entry : blks->entries) {
            if (!entry->isUninstantiated) {
              walk(*entry);
            }
          }
        }
      }
    };
    walk(body);
  }
  auto found = it->second.find(rel);
  return found == it->second.end() ? nullptr : found->second;
}

std::optional<Slang_context::Xmr_element> Slang_context::xmr_resolve_leaf(const slang::ast::InstanceBodySymbol& body, const std::string& rel) {
  if (const auto* whole = xmr_resolve(body, rel)) {
    return Xmr_element{whole, {}, &whole->getType()};
  }
  std::vector<int64_t> idx;
  size_t cut = rel.size();
  while (cut > 0 && rel[cut - 1] == ']') {
    const auto open = rel.rfind('[', cut - 1);
    if (open == std::string::npos) {
      return std::nullopt;
    }
    int64_t k = 0;
    const auto txt = std::string_view(rel).substr(open + 1, cut - open - 2);
    if (const auto [end, ec] = std::from_chars(txt.data(), txt.data() + txt.size(), k); ec != std::errc{} || end != txt.data() + txt.size()) {
      return std::nullopt;
    }
    idx.insert(idx.begin(), k);
    cut = open;
  }
  const auto* sym = idx.empty() ? nullptr : xmr_resolve(body, rel.substr(0, cut));
  if (sym == nullptr) {
    return std::nullopt;
  }
  const slang::ast::Type* type = &sym->getType();
  for (size_t d = 0; d < idx.size(); ++d) {
    const auto& ct = type->getCanonicalType();
    if (ct.kind != SymbolKind::FixedSizeUnpackedArrayType) {
      return std::nullopt;
    }
    type = &ct.as<slang::ast::FixedSizeUnpackedArrayType>().elementType;
  }
  return Xmr_element{sym, std::move(idx), type};
}

// Before the body lowers: one wire per child signal this module reads, for its
// own references and for the exports it passes up from deeper instances.
void Slang_context::declare_xmr_nets(const slang::ast::InstanceBodySymbol& body) {
  using Need = std::function<bool(const Xmr_element&, slang::SourceLocation)>;
  Need need = [&](const Xmr_element& leaf, slang::SourceLocation loc) {
    auto hops = xmr_hops(*leaf.sym, body);
    if (!hops || hops->empty()) {
      return false;
    }
    const auto* inst = hops->front();
    auto key = std::make_pair(inst, xmr_rel(*leaf.sym, *inst) + leaf.suffix());
    if (xmr_nets_.contains(key)) {
      return true;
    }
    if (!leaf.type->isIntegral()) {
      emit_unsupported(loc, "unsupported-hierarchical-reference",
                       "'" + leaf.sym->getHierarchicalPath() + "' is read from another module but is not an integral value",
                       "a child's unpacked array is read one constant element at a time");
      return true;
    }
    auto ti = tinfo(*leaf.type);
    auto name = ref_name_of_raw(unique_suffixed(absl::StrCat(inst->name, "__", xmr_ident(key.second)), "__xmr"));
    builder_.create_declare_stmts(name, "wire", int_max_str(ti.bits, ti.is_signed), int_min_str(ti.bits, ti.is_signed));
    xmr_nets_.emplace(std::move(key), Xmr_net{std::move(name), ti.bits, ti.is_signed});
    return true;
  };

  if (auto it = xmr_exports_.find(&body); it != xmr_exports_.end()) {
    for (const auto& rel : it->second) {
      if (const auto leaf = xmr_resolve_leaf(body, rel)) {
        need(*leaf, leaf->sym->location);
      }
    }
  }
  struct Refs : slang::ast::ASTVisitor<Refs, slang::ast::VisitFlags::AllGood> {
    const Need& need;
    const slang::ast::InstanceBodySymbol& body;
    Refs(const Need& n, const slang::ast::InstanceBodySymbol& b) : need(n), body(b) {}
    void handle(const slang::ast::InstanceSymbol&) {}  // a child's own refs are its business
    void handle(const slang::ast::HierarchicalValueExpression& e) {
      if (is_xmr_kind(e.symbol)) {
        need(Xmr_element{&e.symbol, {}, &e.symbol.getType()}, e.sourceRange.start());
      }
      visitDefault(e);
    }
    void handle(const slang::ast::ElementSelectExpression& es) {
      if (const auto el = xmr_element_of(es, body.asSymbol()); el && need(*el, es.sourceRange.start())) {
        return;
      }
      visitDefault(es);
    }
  };
  Refs refs(need, body);
  body.visit(refs);
}

// After the body lowers: drive every export port of this module.
void Slang_context::bind_xmr_exports(const slang::ast::InstanceBodySymbol& body) {
  auto it = xmr_exports_.find(&body);
  if (it == xmr_exports_.end()) {
    return;
  }
  for (const auto& rel : it->second) {
    const auto leaf = xmr_resolve_leaf(body, rel);
    if (!leaf || !leaf->type->isIntegral()) {
      continue;  // diagnosed in emit_module_io / declare_xmr_nets
    }
    auto ti = tinfo(*leaf->type);
    const slang::SourceRange at(leaf->sym->location, leaf->sym->location);
    const auto hops = xmr_hops(*leaf->sym, body);
    auto value = leaf->idx.empty() ? read_symbol(*leaf->sym, at) : hops && hops->empty() ? read_own_element(*leaf, at) : read_xmr_element(*leaf, at);
    builder_.create_assign_stmts(xmr_port(body, rel), fit_wrap(value, ti.bits, ti.is_signed));
  }
}

// A read of a child's signal: the wire declare_xmr_nets bound for it.
std::optional<std::string> Slang_context::read_xmr(const slang::ast::ValueSymbol& sym, slang::SourceRange range) {
  if (body_ == nullptr || !is_xmr_kind(sym) || sym.getParentScope() == body_) {
    return std::nullopt;
  }
  auto hops = xmr_hops(sym, *body_);
  if (hops && hops->empty()) {
    return std::nullopt;
  }
  if (hops) {
    auto it = xmr_nets_.find(std::make_pair(hops->front(), xmr_rel(sym, *hops->front())));
    if (it != xmr_nets_.end()) {
      return read_leaf(it->second.name);
    }
  }
  emit_unsupported(range, "unsupported-hierarchical-reference",
                   "'" + sym.getHierarchicalPath() + "' is " + (hops ? "a child signal this module cannot bind" : "not below this module"),
                   "only downward reads into child module instances are supported");
  return "0";
}

std::optional<std::string> Slang_context::read_xmr_element(const slang::ast::Expression& expr) {
  const slang::ast::Expression* base = &expr;
  while (base->kind == ExpressionKind::ElementSelect) {
    base = &base->as<slang::ast::ElementSelectExpression>().value();
  }
  if (body_ == nullptr || base->kind != ExpressionKind::HierarchicalValue) {
    return std::nullopt;
  }
  const auto& sym = base->as<slang::ast::HierarchicalValueExpression>().symbol;
  if (!is_xmr_kind(sym) || sym.getParentScope() == body_) {
    return std::nullopt;
  }
  const auto hops = xmr_hops(sym, *body_);
  if (hops && hops->empty()) {
    return std::nullopt;
  }
  if (const auto el = xmr_element_of(expr, body_->asSymbol())) {
    return read_xmr_element(*el, expr.sourceRange);
  }
  emit_unsupported(expr.sourceRange, "unsupported-hierarchical-reference",
                   "'" + sym.getHierarchicalPath() + "' is indexed from another module by a value that is not a constant",
                   "a child's unpacked array is read one constant element at a time");
  return "0";
}

std::string Slang_context::read_xmr_element(const Xmr_element& el, slang::SourceRange range) {
  const auto hops = body_ != nullptr ? xmr_hops(*el.sym, *body_) : std::nullopt;
  if (hops && !hops->empty()) {
    auto it = xmr_nets_.find(std::make_pair(hops->front(), xmr_rel(*el.sym, *hops->front()) + el.suffix()));
    if (it != xmr_nets_.end()) {
      return read_leaf(it->second.name);
    }
  }
  emit_unsupported(
      range, "unsupported-hierarchical-reference",
      "'" + el.sym->getHierarchicalPath() + el.suffix() + "' is " + (hops ? "a child array element this module cannot bind" : "not below this module"),
      "only downward reads into child module instances are supported");
  return "0";
}

std::string Slang_context::read_own_element(const Xmr_element& el, slang::SourceRange range) {
  const auto& sym = *el.sym;
  if (!declared_.contains(&sym) && !input_syms_.contains(&sym)) {
    declare_value_symbol(sym, false);
  }
  if (flat_array_syms_.contains(&sym)) {
    const auto ti = tinfo(*el.type);
    const auto* type = &sym.getType();
    int64_t lo = 0;
    for (const auto k : el.idx) {
      const auto& arr = type->getCanonicalType().as<slang::ast::FixedSizeUnpackedArrayType>();
      const auto at = arr.range.isDescending() ? k - arr.range.lower() : arr.range.upper() - k;
      if (at < 0 || at >= static_cast<int64_t>(arr.range.width())) {
        emit_warning(range, "select-out-of-range", "bitwidth", "constant array select is out of range: reads X");
        return "0";
      }
      type = &arr.elementType;
      lo += at * tinfo(*type).bits;
    }
    auto r = extract_field(to_int_value(read_symbol(sym, range)), lo, ti.bits);
    return ti.is_signed ? builder_.create_sext_stmts(r, std::to_string(ti.bits - 1)) : r;
  }
  const auto mit = mem_info_.find(&sym);
  if (mit == mem_info_.end() || el.idx.size() != mit->second.rank()) {
    emit_unsupported(range, "unsupported-hierarchical-reference",
                     "cannot export element '" + std::string(sym.name) + el.suffix() + "' of an array this module does not lower as a memory");
    return "0";
  }
  const auto& mi = mit->second;
  if (flat_port_syms_.contains(&sym)) {
    const int flat_bits = mi.elem_bits * static_cast<int>(mi.size);
    const int64_t lo_bit = (mi.descending ? el.idx[0] - mi.lower : mi.upper - el.idx[0]) * mi.elem_bits;
    if (lo_bit < 0 || lo_bit + mi.elem_bits > flat_bits) {
      emit_warning(range, "select-out-of-range", "bitwidth", "constant array select is out of range: reads X");
      return "0";
    }
    auto p = to_pattern(to_int_value(read_symbol(sym, range)), flat_bits, false);
    auto r = extract_field(p, lo_bit, mi.elem_bits);
    return mi.elem_signed ? builder_.create_sext_stmts(r, std::to_string(mi.elem_bits - 1)) : r;
  }
  int64_t entry = 0;
  for (size_t k = 0; k < el.idx.size(); ++k) {
    const auto d = mi.dims.empty() ? Mem_info::Dim{mi.lower, mi.size} : mi.dims[k];
    if (el.idx[k] < d.lower || el.idx[k] - d.lower >= d.width) {
      emit_warning(range, "select-out-of-range", "bitwidth", "constant array select is out of range: reads X");
      return "0";
    }
    entry = entry * d.width + (el.idx[k] - d.lower);
  }
  auto value = read_mem_entry(mi, write_target_of(sym), std::to_string(entry));
  return mi.elem_signed ? builder_.create_sext_stmts(value, std::to_string(mi.elem_bits - 1)) : value;
}

void Slang_context::lower_instance(const slang::ast::InstanceSymbol& inst) {
  // A cyclic handshake's forward reference to a not-yet-lowered net is
  // handled by declaring that net a `wire` (position-independent reads), so no
  // transient cycle flag needs preserving across the recursive lower_module.
  const auto& definition = inst.getDefinition();
  const bool liberty_memory = options_.liberty_memories.contains(std::string(definition.name));
  if (liberty_memory) {
    // The sources also define this name (e.g. the behavioral model OpenRAM
    // ships beside its .lib). Slang keeps ONE definition; its DuplicateDefinition
    // can be silenced (-Wno-duplicate-definition), and lowering either side then
    // silently drops the other: the RTL body (macro picked) or the Liberty pins
    // the graph IO is declared from (RTL picked, e.g. via a liblist).
    const bool from_liberty = is_liberty_interface_definition(sm_, definition);
    // liberty_macro_precedence put the macro in a library slang resolves first, so a design
    // source of the same name is shadowed on purpose (never elaborated): not a collision.
    const auto* other
        = from_liberty && !options_.liberty_macro_precedence ? other_root_declaration(body_->getCompilation(), definition, definition.name) : nullptr;
    if (from_liberty && options_.liberty_macro_precedence && liberty_shadow_noted_.insert(std::string(definition.name)).second) {
      if (const auto* shadowed = other_root_declaration(body_->getCompilation(), definition, definition.name)) {
        emit_note(shadowed->header->name.range(), "liberty-macro-shadows-module", "name",
                  "module '" + std::string(definition.name) + "' in the design sources is replaced by the synth.liberty macro of the same name",
                  "set compile.slang.liberty_macro_precedence=false to refuse the collision instead");
      }
    }
    if (!from_liberty || other != nullptr) {
      const auto where = other != nullptr ? other->header->name.range() : slang::SourceRange(definition.location, definition.location);
      emit_error(where, "liberty-memory-name-collision", "name",
                 "module '" + std::string(definition.name) + "' is defined in the design sources and as a synth.liberty memory macro",
                 "remove the behavioral model from the synthesis sources, or rename it");
      return;
    }
  }
  if (!liberty_memory && !lower_module(inst)) {
    return;  // diagnosed inside
  }
  auto callee = module_name_of(inst);
  if (liberty_memory) {
    builder_.lnast->add_external_module(callee);
  }

  proc_kind_ = Proc_kind::none;

  // Lower input connections first, then emit the func_call with named args,
  // then bind outputs. tolg resolves the callee by module name in the
  // registry and emits an Ntype_op::Sub.
  struct Out_conn {
    const slang::ast::PortSymbol* port;
    const slang::ast::Expression* expr;
    bool bundle = false;  // child port is a tuple bundle (M7)
    int pair_owner = 0;   // of an inout (compile.slang.inout_pair)
  };
  std::vector<std::pair<std::string, std::string>> in_args;  // (port, value)
  std::vector<Out_conn> outs;
  std::vector<std::pair<const slang::ast::ValueSymbol*, std::string>> interface_outs;
  size_t n_outputs_total = 0;
  bool any_bundle_out = false;
  static const slang_release::Info no_release;  // a Liberty cell drives its outputs
  const auto& child_release = liberty_memory ? no_release : release_info(*lowering_body(inst));
  n_outputs_total += child_release.out_drive.size() + child_release.pairs.size();

  // Route bits between two leaf tilings of the SAME packed layout WITHOUT a
  // whole-struct reassembly. The two sides can differ in GRAIN — a bundle
  // PORT flattens recursively (`ctrl.req.thread_id`) while a leaf-split
  // struct VAR splits at top level (`ctrl.req` is one leaf) — but both tile
  // the same bit space, so every target field is either tiled exactly by
  // CONTAINED source leaves or is a slice of ONE CONTAINING source leaf.
  // Plans first, emits only on a fully routable mapping (returns false
  // otherwise, with nothing emitted — callers fall back to the flat path).
  // The exact-cover same-sign case passes the value through untouched: the
  // common leaf-to-leaf connect emits ZERO shift/or/mask glue, which is what
  // keeps disjoint fields on separate nets end-to-end (a packed reassembly
  // between two instances unions every field's cone into one node — the
  // false same-cycle ring that refused lhdsuite minion's core<->dcache and
  // core<->vpu control buses).
  auto map_leaves = [&](const std::vector<Struct_info::Field>& tgt, const std::vector<Struct_info::Field>& src,
                        const std::function<std::string(const Struct_info::Field&)>& read_src,
                        const std::function<void(const Struct_info::Field&, const std::string&)>& emit_tgt) -> bool {
    std::vector<std::vector<const Struct_info::Field*>> tiled(tgt.size());
    std::vector<const Struct_info::Field*> container(tgt.size(), nullptr);
    for (size_t i = 0; i < tgt.size(); ++i) {
      const auto& tf = tgt[i];
      int64_t sum = 0;
      for (const auto& sf : src) {
        if (sf.off >= tf.off && sf.off + sf.bits <= tf.off + tf.bits) {
          tiled[i].push_back(&sf);
          sum += sf.bits;
        }
      }
      if (sum == tf.bits && !tiled[i].empty()) {
        continue;
      }
      tiled[i].clear();
      for (const auto& sf : src) {
        if (tf.off >= sf.off && tf.off + tf.bits <= sf.off + sf.bits) {
          container[i] = &sf;
          break;
        }
      }
      if (container[i] == nullptr) {
        return false;  // grains cross a boundary: not routable leaf-wise
      }
    }
    for (size_t i = 0; i < tgt.size(); ++i) {
      const auto& tf = tgt[i];
      if (tiled[i].size() == 1 && tiled[i][0]->off == tf.off && tiled[i][0]->bits == tf.bits && tiled[i][0]->is_signed == tf.is_signed) {
        emit_tgt(tf, read_src(*tiled[i][0]));  // pure alias — no glue
        continue;
      }
      std::string v;
      if (!tiled[i].empty()) {
        for (const auto* sf : tiled[i]) {
          auto sv = to_pattern(to_int_value(read_src(*sf)), sf->bits, sf->is_signed);
          if (sf->off != tf.off) {
            sv = builder_.create_shl_stmts(sv, std::to_string(sf->off - tf.off));
          }
          v = v.empty() ? sv : builder_.create_bit_or_stmts({v, sv});
        }
      } else {
        auto sv = to_pattern(to_int_value(read_src(*container[i])), container[i]->bits, container[i]->is_signed);
        v = extract_field(sv, tf.off - container[i]->off, tf.bits);
      }
      if (tf.is_signed) {
        v = builder_.create_sext_stmts(v, std::to_string(tf.bits - 1));
      }
      emit_tgt(tf, v);
    }
    return true;
  };

  // M7: an input connection to a child BUNDLE port passes ONE NAMED ACTUAL PER
  // LEAF — `store(ref "<port>.<leaf>", v)` on the func_call — exactly mirroring
  // the bundle OUTPUT side below, which already binds each leaf by its dotted
  // name (`tuple_get(t, result, "<port>.<leaf>")`). tolg binds a named actual by
  // exact GraphIO input name, so this works at ANY nesting depth.
  //
  // It used to pass a single TUPLE literal instead — tuple_add(tmp, store(field,
  // v)...) plus `store(port, ref tmp)` — and uPass_runner then had to re-expand
  // that tuple onto the child's flat leaf params. That expansion is ONE LEVEL
  // only: once a nested struct flattens to dotted leaves (`din.req.bid`), the
  // tuple's dotted keys become a NESTED bundle, `try_tuple_shape` reports the
  // top level (`req`), `<prefix>.req` is not a leaf param, the expansion fails,
  // the caller falls back to passing the struct WHOLE, and every instantiation
  // dies with `fcall-unknown-arg`. Emitting the leaves directly sidesteps the
  // re-expansion entirely and keeps input/output symmetric.
  //
  // expr == nullptr is the unconnected-input x per field.
  auto build_bundle_actual = [&](const slang::ast::PortSymbol& bport, const slang::ast::Expression* aexpr) -> void {
    auto pfields = struct_port_fields(bport.getType());
    bool done = false;
    if (aexpr == nullptr) {  // unconnected bundle input: every field reads x
      for (const auto& f : pfields) {
        in_args.emplace_back(absl::StrCat(bport.name, ".", f.name),
                             f.is_signed ? std::string("0sb?") : absl::StrCat("0ub", std::string(static_cast<size_t>(f.bits), '?')));
      }
      done = true;
    } else {
      const slang::ast::Expression* pe = aexpr;
      while (pe->kind == ExpressionKind::Conversion) {
        pe = &pe->as<slang::ast::ConversionExpression>().operand();
      }
      // A peeled Conversion may change the flat WIDTH (packed casts are
      // bit-pattern-preserving, so equal width means offsets line up); the
      // leaf routing below is offset-based, so gate on width equality.
      if (pe->kind == ExpressionKind::NamedValue && tinfo(*pe->type).bits == tinfo(bport.getType()).bits) {
        const auto& asym = pe->as<slang::ast::NamedValueExpression>().symbol;
        auto emit_arg = [&](const Struct_info::Field& tf, const std::string& v) { in_args.emplace_back(absl::StrCat(bport.name, ".", tf.name), v); };
        if (const auto* bsi = bundle_port_of(asym)) {  // (b) the parent's OWN bundle port: per-leaf reads
          const auto afields = bsi->fields;            // copy: builder calls can rehash the map
          auto aname = bundle_port_read_base(asym);
          done = map_leaves(pfields, afields, [&](const Struct_info::Field& sf) { return read_leaf(absl::StrCat(aname, ".", sf.name)); }, emit_arg);
        } else if (is_scalar_struct_var(asym)) {  // (a) a local bundle struct var: per-leaf reads
          if (!declared_.contains(&asym)) {
            declare_value_symbol(asym, /*force_reg=*/false);
          }
          if (auto it = struct_var_info_.find(&asym); it != struct_var_info_.end()) {
            const bool a_is_tuple = it->second.is_tuple;
            const auto afields = it->second.fields;  // copy: builder calls can rehash the map
            auto aname = lname_of(asym);
            done = map_leaves(
                pfields, afields,
                [&](const Struct_info::Field& sf) { return a_is_tuple ? read_struct_field_get(aname, sf.name) : read_leaf(absl::StrCat(aname, ".", sf.name)); },
                emit_arg);
          }
        }
      }
    }
    if (!done) {  // (c) generic: lower the actual flat, slice per field (always correct)
      auto v = to_int_value(lower_rvalue(*aexpr));
      auto pi = tinfo(bport.getType());
      auto ei = tinfo(*aexpr->type);
      v = materialize_conversion(v, ei.bits, ei.is_signed, pi.bits, pi.is_signed, value_width(*aexpr));
      auto p = to_pattern(v, pi.bits, pi.is_signed);
      for (const auto& f : pfields) {
        auto fv = extract_field(p, f.off, f.bits);
        if (f.is_signed) {
          fv = builder_.create_sext_stmts(fv, std::to_string(f.bits - 1));
        }
        in_args.emplace_back(absl::StrCat(bport.name, ".", f.name), fv);
      }
    }
  };

  // The instance runs only after every input is read. A net it also drives through an output connection
  // (`.yumi_i(rdy[i] & v_o[i])` next to `.v_o(v_o[i])`, a handshake feeding its own output back) is redirected
  // to its mut accumulator while this driver emits; reading that here would see the accumulator's poison
  // initializer instead of the net, so inputs read the resolved wire. The output bindings below write the
  // accumulator again.
  std::vector<std::pair<const slang::ast::Symbol*, std::string>> input_phase;  // (net, accumulator lname)
  if (split_redirects_ != nullptr) {
    for (const auto& [net, resolved] : *split_redirects_) {
      if (auto it = wire_split_tmp_.find(net); it != wire_split_tmp_.end() && sym_lname_[net] == it->second) {
        input_phase.emplace_back(net, it->second);
        sym_lname_[net] = resolved;
      }
    }
  }
  const auto end_input_phase = [&]() {
    for (const auto& [net, accumulator] : input_phase) {
      sym_lname_[net] = accumulator;
    }
    input_phase.clear();
  };

  absl::flat_hash_set<std::string_view> seen_port_names;  // a port listed twice under --compat=vcs: the first wins
  for (const auto* conn : inst.getPortConnections()) {
    if (conn->port.kind == SymbolKind::InterfacePort) {
      const auto& port = conn->port.as<slang::ast::InterfacePortSymbol>();
      for (const auto& leaf : interface_port_leaves(port, conn->getIfaceConn())) {
        auto path = absl::StrCat(port.name, leaf.output ? "__out." : "__in.", leaf.field);
        if (leaf.output) {
          interface_outs.emplace_back(leaf.signal, std::move(path));
          ++n_outputs_total;
          any_bundle_out = true;
        } else {
          in_args.emplace_back(std::move(path), read_symbol(*leaf.signal, slang::SourceRange(inst.location, inst.location)));
        }
      }
      continue;
    }
    if (conn->port.kind != SymbolKind::Port) {
      end_input_phase();
      emit_unsupported(inst.location, "unsupported-port-conn", std::string("instance '") + std::string(inst.name) + "' connects an unsupported port kind");
      return;
    }
    const auto& port = conn->port.as<slang::ast::PortSymbol>();
    if (port.isNullPort) {
      continue;
    }
    if (!port.name.empty() && !seen_port_names.insert(port.name).second) {
      continue;
    }
    const auto* expr = conn->getExpression();
    const bool is_out = port_is_output(port);
    if (liberty_memory && !is_out && expr != nullptr) {
      const auto* actual = expr;
      while (actual->kind == ExpressionKind::Conversion && actual->as<slang::ast::ConversionExpression>().isImplicit()) {
        actual = &actual->as<slang::ast::ConversionExpression>().operand();
      }
      const auto width = tinfo(port.getType()).bits;
      if (tinfo(*actual->type).bits > width && value_width(*actual).value_or(width + 1) > width) {
        if (!options_.liberty_allow_truncation) {
          emit_unsupported(inst.location, "liberty-memory-port-truncation",
                           "Liberty cell '" + callee + "' input '" + std::string(port.name) + "' would discard address/data bits",
                           "use a matching macro interface or explicit, semantically validated banking logic, or opt in to "
                           "Verilog truncation with --set compile.slang.liberty_allow_truncation=true");
          end_input_phase();
          return;
        }
        emit_warning(slang::SourceRange(inst.location, inst.location), "liberty-memory-port-truncation", "unsupported",
                     "Liberty cell '" + callee + "' input '" + std::string(port.name) + "' truncates a wider actual to " + std::to_string(width)
                         + " bits (liberty_allow_truncation)",
                     "the upper bits are discarded, as Verilog and Yosys do");
      }
    }
    if (!port_direction_supported(port)) {
      emit_unsupported(inst.location, "unsupported-inout-port",
                       std::string("instance '") + std::string(inst.name) + "' connects inout port '" + std::string(port.name) + "'", kInoutHint);
      end_input_phase();
      return;
    }
    if (const auto pair = child_release.pairs.find(port.name); pair != child_release.pairs.end()) {
      ++n_outputs_total;
      const auto pi = tinfo(port.getType());
      auto value = unknown_text(pi.bits);
      auto driven = slang_release::Drive::zero(pi.bits);
      if (expr != nullptr) {
        const auto* target = expr;
        target = &slang_release::output_target(*target);
        if (tinfo(*target->type).bits != pi.bits) {
          emit_unsupported(target->sourceRange, "unsupported-inout-port",
                           absl::StrCat("the inout port '", port.name, "' has ", pi.bits, " bits, and its connection ", tinfo(*target->type).bits));
          end_input_phase();
          return;
        }
        set_pending_loc(target->sourceRange);
        if (reads_input_pin(child_release, port, *target)) {
          value = to_pattern(to_int_value(lower_rvalue(*target)), pi.bits, tinfo(*target->type).is_signed);
          driven = lower_drive(*target);
        } else {
          outs.push_back({&port, target, false, ++pair_count_});
          read_others(*target, pair_count_, value, driven);
        }
        clear_pending_loc();
      }
      in_args.emplace_back(ref_name_of_raw(pair->second.in), pi.is_signed ? fit_wrap(value, pi.bits, true) : value);
      in_args.emplace_back(ref_name_of_raw(pair->second.in_drive), drive_bits(driven));
      continue;
    }
    // M7: the SAME type-only rule the child def used — parents and children
    // stay consistent because neither consults body uses.
    const bool bundle = bundle_port_qualifies(port, callee);
    if (is_out) {
      ++n_outputs_total;
      any_bundle_out |= bundle;
    }

    if (expr == nullptr) {  // unconnected
      if (!is_out) {
        if (bundle) {
          set_pending_loc(inst.location);
          build_bundle_actual(port, nullptr);  // appends one named arg per leaf
          clear_pending_loc();
        } else {
          auto ti = tinfo(port.getType());
          // unconnected input reads x (compile.slang.unconnected_input=zero|one: that constant)
          std::string qmarks(static_cast<size_t>(ti.bits), options_.unconnected_input == 'x' ? '?' : options_.unconnected_input);
          // A Verilog escaped identifier may contain dots (`\\io_in.field `).
          // Keep that as ONE literal named argument, matching the backticked
          // formal emitted above; an unquoted dotted ref is parsed by upass as
          // a bundle path and fails with fcall-unknown-arg on cgen's own output.
          const std::string* pull_digits = nullptr;
          if (const auto pull = child_release.in_pull.find(port.name); pull != child_release.in_pull.end()) {
            pull_digits = &pull->second;
            for (size_t i = 0; i < qmarks.size(); ++i) {
              const auto digit = pull->second[i];
              qmarks[i] = digit == 'z' ? qmarks[i] : digit == 'x' ? '?' : digit;
            }
          }
          const bool fits = !ti.is_signed || qmarks.find_first_not_of('?') == std::string::npos;
          in_args.emplace_back(ref_name_of_raw(port.name), absl::StrCat(fits ? "0ub" : "0sb", qmarks));
          if (const auto it = child_release.in_drive.find(port.name); it != child_release.in_drive.end()) {
            auto mask = std::string(qmarks.size(), '0');
            for (size_t i = 0; i < mask.size(); ++i) {
              mask[i] = qmarks[i] != '?' || (pull_digits != nullptr && (*pull_digits)[i] == 'x') ? '1' : '0';
            }
            in_args.emplace_back(ref_name_of_raw(it->second), absl::StrCat("0ub", mask));
          }
        }
      }
      continue;
    }

    if (is_out) {
      // slang wraps output connections as `<expr> = EmptyArgument`.
      expr = &slang_release::output_target(*expr);
      outs.push_back({&port, expr, bundle});
    } else if (bundle) {
      set_pending_loc(expr->sourceRange);
      build_bundle_actual(port, expr);  // appends one named arg per leaf
      clear_pending_loc();
    } else {
      set_pending_loc(expr->sourceRange);
      const Eval_once once(*this);
      auto v = to_int_value(lower_rvalue(*expr));
      auto pi = tinfo(port.getType());
      auto ei = tinfo(*expr->type);
      v = materialize_conversion(v, ei.bits, ei.is_signed, pi.bits, pi.is_signed, value_width(*expr));
      const auto pull = child_release.in_pull.find(port.name);
      const auto test = child_release.in_drive.find(port.name);
      if (pull != child_release.in_pull.end() || test != child_release.in_drive.end()) {
        auto driven = drive_resize(lower_drive(*expr), ei.is_signed, pi.bits);
        if (pull != child_release.in_pull.end()) {
          write_child_pull(*expr, pull->second);
          std::tie(v, driven) = pulled_value(v, pi, driven, pull->second);
        }
        if (test != child_release.in_drive.end()) {
          in_args.emplace_back(ref_name_of_raw(test->second), drive_bits(driven));
        }
      }
      in_args.emplace_back(ref_name_of_raw(port.name), v);
      clear_pending_loc();
    }
  }
  end_input_phase();

  auto& ln = *builder_.lnast;
  set_pending_loc(inst.location);
  auto fcall_idx = builder_.add_child(Lnast_ntype::create_func_call());
  // Use the RTL instance name (id_ex, if_id, …) as the call result ref so the
  // tolg Sub instance gets named after the instance (mirrors Pyrope, where the
  // call dst is the instance name). This is what `get_hier_name()` reports as
  // the Verilog-style hierarchy component. Fall back to a temp for an unnamed
  // instance.
  // `ref_name_of_raw`, not the raw name: an ESCAPED instance id (`\mem.a` — the
  // spelling cgen emits for a detupled memory's wrapper) carries a '.', which an
  // unquoted LNAST ref reads as a bundle FIELD PATH; the symbol table asserts on
  // a dotted var long before tolg gets to name the Sub. Ordinary names are
  // returned unchanged.
  auto arr_name = inst.name.empty() ? slang_array_element_name(inst) : std::string{};
  // The generate-block prefix belongs to an INSTANCE name exactly as it belongs
  // to a net's (`lname_of`). Two instances of the same module in one genvar loop
  // carry the SAME `inst.name` -- SystemVerilog tells them apart only by the
  // generate index (`gen_lp[0].u_dl` vs `gen_lp[1].u_dl`) -- so dropping the
  // prefix minted two Subs, and after flatten two REGISTERS, under one
  // hierarchical name. Everything downstream that keys on a name then has to
  // invent a tiebreak, and pass/abc's register read-back invents it on the IMPL
  // SIDE ONLY (`<name>__dup1`): the post-synthesis LEC pairs state BY NAME, so a
  // latent naming collision became a hard REFUTED for every design with a
  // replicated sub-module, but only with `pass.abc.register=true` (bedrock's
  // br_fifo_shared_* family, 11 lhdtrack rtl-vs-netlist rows).
  auto qualify = [&](const std::string& raw) {
    return genblk_prefix_.empty() ? Slang_context::ref_name_of_raw(raw) : Slang_context::ref_name_of_raw(absl::StrCat(genblk_prefix_, raw));
  };
  auto result = inst.name.empty() ? (arr_name.empty() ? builder_.create_lnast_tmp() : qualify(arr_name)) : qualify(std::string(inst.name));
  ln.add_child(fcall_idx, Lnast_node::create_ref(result));
  ln.add_child(fcall_idx, liberty_memory ? Lnast_node::create_const("'lg:" + callee + "'") : Lnast_node::create_ref(ref_name_of_raw(callee)));
  const auto synthesis = synth_attributes(body_->getCompilation().getAttributes(inst), 3);
  if (!synthesis.empty()) {
    auto arg = ln.add_child(fcall_idx, Lnast_ntype::create_store());
    ln.add_child(arg, Lnast_node::create_ref("__synth_call"));
    ln.add_child(arg, Lnast_node::create_const("'" + livehd::synth_attr::encode(synthesis) + "'"));
  }
  for (const auto& [pname, v] : in_args) {
    auto arg = ln.add_child(fcall_idx, Lnast_ntype::create_store());
    ln.add_child(arg, Lnast_node::create_ref(pname));
    builder_.add_value_child_pub(arg, v);
  }

  // Bind outputs: a single-output callee's result is the value itself;
  // multi-output callees yield a tuple read by field name. A BUNDLE output is
  // per-leaf dotted ports on the Sub, so even a lone bundle output makes the
  // instance result MULTI-output (dotted tuple_get path, never bare result).
  // The child's xmr exports are outputs too, bound or not.
  const std::vector<std::string>* xmr_outs = nullptr;
  if (!liberty_memory) {
    if (auto it = xmr_exports_.find(lowering_body(inst)); it != xmr_exports_.end()) {
      xmr_outs = &it->second;
      n_outputs_total += xmr_outs->size();
    }
  }
  const bool single_out = n_outputs_total == 1 && !any_bundle_out;
  if (xmr_outs != nullptr) {
    for (const auto& rel : *xmr_outs) {
      auto it = xmr_nets_.find(std::make_pair(&inst, rel));
      if (it == xmr_nets_.end()) {
        continue;  // another parent of this module reads it
      }
      auto value = result;
      if (!single_out) {
        value = builder_.create_lnast_tmp();
        auto get = builder_.add_child(Lnast_ntype::create_tuple_get());
        ln.add_child(get, Lnast_node::create_ref(value));
        ln.add_child(get, Lnast_node::create_ref(result));
        ln.add_child(get, Lnast_node::create_const(xmr_port(*lowering_body(inst), rel)));
      }
      builder_.create_assign_stmts(it->second.name, fit_wrap(value, it->second.bits, it->second.is_signed));
    }
  }
  for (const auto& [signal, path] : interface_outs) {
    const auto value = builder_.create_lnast_tmp();
    auto get = builder_.add_child(Lnast_ntype::create_tuple_get());
    ln.add_child(get, Lnast_node::create_ref(value));
    ln.add_child(get, Lnast_node::create_ref(result));
    ln.add_child(get, Lnast_node::create_const(path));
    note_write(*signal, false, inst.location);
    auto ti = tinfo(signal->getType());
    builder_.create_assign_stmts(lname_of(*signal), fit_wrap(value, ti.bits, ti.is_signed));
  }
  // The connection of an output port is an assignment, which widens the value by the sign of the port.
  const auto output_value = [&](const std::string& v, const Tinfo& pi, const Tinfo& ei) {
    if (pi.is_signed && !ei.is_signed && ei.bits > pi.bits) {
      return trunc_to(v, ei.bits);
    }
    return materialize_conversion(v, pi.bits, pi.is_signed, ei.bits, ei.is_signed);
  };
  for (const auto& oc : outs) {
    std::string v;
    if (oc.bundle) {
      // M7: read each leaf via ONE tuple_get with the DOTTED name (the form
      // tolg matches via its quoted-string path). When the actual is itself a
      // leaf-carrying target (the parent's own bundle port, or a leaf-split
      // struct var), route LEAF-TO-LEAF via map_leaves — the flat
      // reassemble-then-resplit below unions every child output's cone into
      // one Or node, which reads back as "every field depends on every
      // input" and manufactures false same-cycle rings between instances
      // (minion's intpipe<->dcache control bus). The flat path remains as
      // the general fallback (width-changing conversions, exotic actuals).
      auto pfields = struct_port_fields(oc.port->getType());
      auto read_out_leaf = [&](const Struct_info::Field& f) {
        auto tg = builder_.add_child(Lnast_ntype::create_tuple_get());
        auto t = builder_.create_lnast_tmp();
        ln.add_child(tg, Lnast_node::create_ref(t));
        ln.add_child(tg, Lnast_node::create_ref(result));
        ln.add_child(tg, Lnast_node::create_const(absl::StrCat(oc.port->name, ".", f.name)));
        return t;
      };
      {
        const slang::ast::Expression* pe = oc.expr;
        while (pe->kind == ExpressionKind::Conversion) {
          pe = &pe->as<slang::ast::ConversionExpression>().operand();
        }
        bool routed = false;
        if (pe->kind == ExpressionKind::NamedValue && tinfo(*pe->type).bits == tinfo(oc.port->getType()).bits && !is_release_target(*pe)) {
          const auto& asym = pe->as<slang::ast::NamedValueExpression>().symbol;
          bool noted = false;
          auto note_once = [&]() {
            if (!noted) {
              note_write(asym, current_assign_nonblocking_, oc.expr->sourceRange.start());
              noted = true;
            }
          };
          if (const auto* bsi = bundle_port_of(asym)) {
            const auto afields = bsi->fields;  // copy: builder calls can rehash the map
            auto base = bundle_port_body_base(asym);
            routed = map_leaves(afields, pfields, read_out_leaf, [&](const Struct_info::Field& tf, const std::string& leaf) {
              note_once();
              emit_leaf_store(absl::StrCat(base, ".", tf.name), leaf);
            });
          } else if (is_scalar_struct_var(asym)) {
            if (!declared_.contains(&asym)) {
              declare_value_symbol(asym, /*force_reg=*/false);
            }
            if (auto it = struct_var_info_.find(&asym); it != struct_var_info_.end()) {
              const bool a_is_tuple = it->second.is_tuple;
              const auto afields = it->second.fields;  // copy: builder calls can rehash the map
              auto aname = lname_of(asym);
              routed = map_leaves(afields, pfields, read_out_leaf, [&](const Struct_info::Field& tf, const std::string& leaf) {
                note_once();
                if (a_is_tuple) {
                  emit_struct_field_set(aname, tf.name, leaf);
                } else {
                  emit_leaf_store(absl::StrCat(aname, ".", tf.name), leaf);
                }
              });
            }
          }
        }
        if (routed) {
          continue;
        }
      }
      std::string acc;
      for (const auto& f : pfields) {
        auto tg = builder_.add_child(Lnast_ntype::create_tuple_get());
        auto t = builder_.create_lnast_tmp();
        ln.add_child(tg, Lnast_node::create_ref(t));
        ln.add_child(tg, Lnast_node::create_ref(result));
        ln.add_child(tg, Lnast_node::create_const(absl::StrCat(oc.port->name, ".", f.name)));
        auto placed = to_pattern(t, f.bits, f.is_signed);
        if (f.off != 0) {
          placed = builder_.create_shl_stmts(placed, std::to_string(f.off));
        }
        acc = acc.empty() ? placed : builder_.create_bit_or_stmts({acc, placed});
      }
      v = acc.empty() ? std::string{"0"} : acc;
    } else if (single_out) {
      v = result;
    } else {
      auto tg = builder_.add_child(Lnast_ntype::create_tuple_get());
      auto t = builder_.create_lnast_tmp();
      ln.add_child(tg, Lnast_node::create_ref(t));
      ln.add_child(tg, Lnast_node::create_ref(result));
      ln.add_child(tg, Lnast_node::create_const(oc.port->name));
      v = t;
    }
    auto pi = tinfo(oc.port->getType());
    auto ei = tinfo(*oc.expr->type);
    // An output port bound to a bundle-declared struct var (ExeUnitImp_4/
    // VSetRiWvf `_vsetModule_io_out`) is split onto the per-field leaves
    // inside assign_to (assign_struct_whole_value) — a flat store would be
    // dead (reads resolve through the leaves; the .prp text round-trip used
    // to lose the flat↔leaf relation, and a nested-struct var dropped the
    // binding entirely). Guard: prp-v2prp2v/prp-simfail-instance_out_struct_ident.
    v = output_value(v, pi, ei);
    const auto drive = child_release.out_drive.find(oc.port->name);
    const auto open = child_release.undriven_out.find(oc.port->name);
    if (oc.pair_owner != 0) {
      auto tg = builder_.add_child(Lnast_ntype::create_tuple_get());
      auto t = builder_.create_lnast_tmp();
      ln.add_child(tg, Lnast_node::create_ref(t));
      ln.add_child(tg, Lnast_node::create_ref(result));
      ln.add_child(tg, Lnast_node::create_const(child_release.pairs.at(std::string(oc.port->name)).drive));
      pair_owner_ = oc.pair_owner;
      write_structural(*oc.expr, to_pattern(v, ei.bits, ei.is_signed), mask_drive(pi.bits, t), {}, oc.expr->sourceRange);
      pair_owner_ = 0;
      continue;
    }
    if (drive == child_release.out_drive.end() && !is_release_target(*oc.expr)) {
      assign_to(*oc.expr, v);
      continue;
    }
    auto driven = open != child_release.undriven_out.end() && open->second ? slang_release::Drive::zero(pi.bits) : slang_release::Drive::ones(pi.bits);
    if (drive != child_release.out_drive.end()) {
      auto tg = builder_.add_child(Lnast_ntype::create_tuple_get());
      auto t = builder_.create_lnast_tmp();
      ln.add_child(tg, Lnast_node::create_ref(t));
      ln.add_child(tg, Lnast_node::create_ref(result));
      ln.add_child(tg, Lnast_node::create_const(drive->second));
      driven = mask_drive(pi.bits, t);
    }
    write_structural(*oc.expr, to_pattern(v, ei.bits, ei.is_signed), drive_resize(driven, pi.is_signed, ei.bits), {}, oc.expr->sourceRange);
  }
  clear_pending_loc();
}

void Slang_context::lower_unknown_instance(const slang::ast::UninstantiatedDefSymbol& inst, const std::vector<bool>& conn_is_out) {
  std::string callee{inst.definitionName};
  if (callee.empty()) {
    emit_unsupported(inst.location, "unknown-module", std::string("instance '") + std::string(inst.name) + "' has no definition name");
    return;
  }
  auto conns = inst.getPortConnections();
  auto names = inst.getPortNames();

  if (unknown_warned_.insert(callee).second) {
    emit_warning(slang::SourceRange(inst.location, inst.location), "unknown-module-blackbox", "unsupported",
                 std::string("module '") + callee
                     + "' has no definition; kept as a blackbox instance (port directions inferred, an `import` is "
                       "emitted on the pyrope output)",
                 "provide the module source, or supply a matching pyrope module at recompile time");
  }
  if (!inst.paramExpressions.empty()) {
    emit_warning(
        slang::SourceRange(inst.location, inst.location), "unknown-module-params", "unsupported",
        std::string("parameter bindings of blackbox instance '") + std::string(inst.name) + "' ('" + callee + "') are dropped (no definition to bind against)");
  }

  proc_kind_ = Proc_kind::none;

  // Mirror lower_instance, minus everything that needs the definition: no
  // port types (values pass self-determined, no materialize_conversion) and
  // the connection count stands in for the callee's output arity.
  struct Out_conn {
    std::string name;
    const slang::ast::Expression* expr;
  };
  std::vector<std::pair<std::string, std::string>> in_args;  // (port, value)
  std::vector<Out_conn> outs;

  for (size_t i = 0; i < conns.size(); ++i) {
    const auto* pe = unknown_conn_expr(conns[i]);
    if (pe == nullptr) {  // unconnected `.p()`
      continue;
    }
    std::string_view pname = i < names.size() ? names[i] : std::string_view{};
    if (pname.empty()) {
      emit_unsupported(inst.location, "unknown-module-ordered-conn",
                       std::string("instance '") + std::string(inst.name) + "' of unknown module '" + callee
                           + "' uses ordered port connections (name/direction inference needs named ports)",
                       "use named `.port(expr)` connections");
      return;
    }
    const auto& expr = *pe;
    if (i < conn_is_out.size() && conn_is_out[i]) {
      outs.push_back({std::string(pname), &expr});
    } else {
      set_pending_loc(expr.sourceRange);
      auto v = to_int_value(lower_rvalue(expr));
      clear_pending_loc();
      in_args.emplace_back(std::string(pname), v);
    }
  }

  // Keep the same inferred interface in the graph flow. An external import
  // alone is enough for source export, but tolg needs a typed, body-less unit.
  // The stub is queued now (callee before caller) and its io is written at
  // pick_lnast, once every instance has contributed its connected ports.
  auto [itf_it, inserted] = unknown_interfaces_.try_emplace(callee);
  auto& itf = itf_it->second;
  if (inserted) {
    itf.stub = std::make_shared<Lnast>(callee);
    itf.stub->set_lambda_kind("mod");
    itf.stub->set_verilog_origin(true);
    itf.stub->set_blackbox(true);
    ordered_lnasts_.push_back(itf.stub);
  }
  for (size_t i = 0; i < conns.size(); ++i) {
    const auto* expr = unknown_conn_expr(conns[i]);
    if (!expr) {
      continue;  // unconnected here; another instance may still connect it
    }
    const bool is_out = i < conn_is_out.size() && conn_is_out[i];
    const auto ti = tinfo(*expr->type);
    const std::string name(names[i]);
    auto [port_it, fresh] = itf.ports.try_emplace(name, Unknown_port{is_out, ti.bits, ti.is_signed});
    if (fresh) {
      itf.order.push_back(name);
      continue;
    }
    auto& p = port_it->second;
    if (p.is_out != is_out) {
      emit_unsupported(inst.location, "unknown-module-interface", "inconsistent inferred direction for port '" + name + "' of unknown module '" + callee + "'",
                       "provide a module declaration with explicit port directions and widths");
      return;
    }
    p.bits = std::max(p.bits, ti.bits);
    p.is_signed = p.is_signed && ti.is_signed;
  }
  // A lone connected output binds the call result itself (single_out below),
  // which is only right while the stub has exactly one output.
  itf.single_out_bound = itf.single_out_bound || outs.size() == 1;
  const auto n_outs = std::count_if(itf.ports.begin(), itf.ports.end(), [](const auto& kv) { return kv.second.is_out; });
  if (itf.single_out_bound && n_outs > 1) {
    emit_unsupported(inst.location, "unknown-module-interface",
                     "unknown module '" + callee + "' is instantiated with a single connected output and, elsewhere, with more outputs",
                     "connect the same outputs on every instance, or provide a module declaration");
    return;
  }

  auto& ln = *builder_.lnast;
  set_pending_loc(inst.location);
  auto fcall_idx = builder_.add_child(Lnast_ntype::create_func_call());
  // `ref_name_of_raw`, not the raw name: an ESCAPED instance id (`\mem.a` — the
  // spelling cgen emits for a detupled memory's wrapper) carries a '.', which an
  // unquoted LNAST ref reads as a bundle FIELD PATH; the symbol table asserts on
  // a dotted var long before tolg gets to name the Sub. Ordinary names are
  // returned unchanged.
  auto arr_name = inst.name.empty() ? slang_array_element_name(inst) : std::string{};
  // The generate-block prefix belongs to an INSTANCE name exactly as it belongs
  // to a net's (`lname_of`). Two instances of the same module in one genvar loop
  // carry the SAME `inst.name` -- SystemVerilog tells them apart only by the
  // generate index (`gen_lp[0].u_dl` vs `gen_lp[1].u_dl`) -- so dropping the
  // prefix minted two Subs, and after flatten two REGISTERS, under one
  // hierarchical name. Everything downstream that keys on a name then has to
  // invent a tiebreak, and pass/abc's register read-back invents it on the IMPL
  // SIDE ONLY (`<name>__dup1`): the post-synthesis LEC pairs state BY NAME, so a
  // latent naming collision became a hard REFUTED for every design with a
  // replicated sub-module, but only with `pass.abc.register=true` (bedrock's
  // br_fifo_shared_* family, 11 lhdtrack rtl-vs-netlist rows).
  auto qualify = [&](const std::string& raw) {
    return genblk_prefix_.empty() ? Slang_context::ref_name_of_raw(raw) : Slang_context::ref_name_of_raw(absl::StrCat(genblk_prefix_, raw));
  };
  auto result = inst.name.empty() ? (arr_name.empty() ? builder_.create_lnast_tmp() : qualify(arr_name)) : qualify(std::string(inst.name));
  ln.add_child(fcall_idx, Lnast_node::create_ref(result));
  ln.add_child(fcall_idx, Lnast_node::create_ref(ref_name_of_raw(callee)));
  for (const auto& [pname, v] : in_args) {
    auto arg = ln.add_child(fcall_idx, Lnast_ntype::create_store());
    ln.add_child(arg, Lnast_node::create_ref(pname));
    builder_.add_value_child_pub(arg, v);
  }

  // Output arity is a guess: every CONNECTED inferred output is assumed to be
  // a real callee output (SRAM-macro style blackboxes connect them all), so
  // exactly one binds the call result directly and several read tuple fields.
  const bool single_out = outs.size() == 1;
  for (const auto& oc : outs) {
    std::string v;
    if (single_out) {
      v = result;
    } else {
      auto tg = builder_.add_child(Lnast_ntype::create_tuple_get());
      auto t = builder_.create_lnast_tmp();
      ln.add_child(tg, Lnast_node::create_ref(t));
      ln.add_child(tg, Lnast_node::create_ref(result));
      ln.add_child(tg, Lnast_node::create_const(oc.name));
      v = t;
    }
    assign_to(*oc.expr, v);
  }
  clear_pending_loc();

  builder_.lnast->add_external_module(callee);
}

void set_emit_source_manager(const slang::SourceManager* sm) { tls_emit_sm = sm; }
