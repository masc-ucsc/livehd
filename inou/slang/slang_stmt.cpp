// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

// Statement lowering. Structured statements stay
// structured: if/case become LNAST if/unique_if tree nodes and the upass SSA
// machinery does branch merging. Loops are const-evaluated and unrolled
// slang-side with a capped, diagnosed budget (yosys-slang
// UnrollLimitTracking is the model): loop variables become EvalContext
// locals so tier-1 constant folding sees them.

#include <format>
#include <functional>

#include "slang/ast/ASTVisitor.h"
#include "slang/ast/Statement.h"
#include "slang/ast/expressions/CallExpression.h"
#include "slang/ast/symbols/AttributeSymbol.h"
#include "slang/ast/symbols/SubroutineSymbols.h"
#include "slang/syntax/AllSyntax.h"
#include "slang_context.hpp"

using slang::ast::StatementKind;

namespace {
// Defined below, next to the other loop helpers; declared here because the
// statement-list lowering needs it. (Two anonymous namespaces in one TU are
// the same namespace, so this is a plain forward declaration.)
bool subtree_has_break(const slang::ast::Statement& stmt);
bool subtree_has_return(const slang::ast::Statement& stmt);

// Where does a loop body write one of `syms`? A statement such as `i = i + 1;` is no more than that write; `nested` is
// any other.
struct Counter_writes : public slang::ast::ASTVisitor<Counter_writes, slang::ast::VisitFlags::AllGood> {
  absl::flat_hash_set<const slang::ast::ValueSymbol*> syms;
  absl::flat_hash_set<const slang::ast::SubroutineSymbol*> called;
  const slang::ast::Expression* alone = nullptr;
  const slang::ast::Expression* nested = nullptr;

  void note(const slang::ast::Expression& target, const slang::ast::Expression& write) {
    if (target.kind == slang::ast::ExpressionKind::Concatenation) {
      for (const auto* op : target.as<slang::ast::ConcatenationExpression>().operands()) {
        note(*op, write);
      }
    } else if (syms.contains(lhs_base_symbol(target))) {
      nested = &write;
    }
  }
  void handle(const slang::ast::ExpressionStatement& stmt) {
    const slang::ast::Expression* target = nullptr;
    if (const auto* assign = stmt.expr.as_if<slang::ast::AssignmentExpression>(); assign != nullptr && !assign->isNonBlocking()) {
      target = &assign->left();
    } else if (const auto* unary = stmt.expr.as_if<slang::ast::UnaryExpression>(); unary != nullptr && slang::ast::OpInfo::isLValue(unary->op)) {
      target = &unary->operand();
    }
    if (target != nullptr && target->kind == slang::ast::ExpressionKind::NamedValue && syms.contains(lhs_base_symbol(*target))) {
      alone = &stmt.expr;
      if (const auto* assign = stmt.expr.as_if<slang::ast::AssignmentExpression>()) {
        assign->right().visit(*this);
      }
      return;
    }
    visitDefault(stmt);
  }
  void handle(const slang::ast::AssignmentExpression& e) {
    note(e.left(), e);
    visitDefault(e);
  }
  void handle(const slang::ast::UnaryExpression& e) {
    if (slang::ast::OpInfo::isLValue(e.op)) {
      note(e.operand(), e);
    }
    visitDefault(e);
  }
  void handle(const slang::ast::CallExpression& e) {
    if (!e.isSystemCall()) {
      const auto* sub = std::get<const slang::ast::SubroutineSymbol*>(e.subroutine);
      if (called.insert(sub).second) {
        const auto before = alone;
        sub->getBody().visit(*this);
        if (alone != before) {
          nested = &e;
        }
      }
    }
    visitDefault(e);
  }
};

// Synthesis assertion macros commonly call an empty, zero-argument task.
// Only structural no-ops qualify: declarations, expressions, timing controls,
// and calls must still go through normal lowering and diagnostics.
bool empty_task_body(const slang::ast::Statement& stmt) {
  if (stmt.kind == StatementKind::Empty) {
    return true;
  }
  if (stmt.kind == StatementKind::Block) {
    const auto& block = stmt.as<slang::ast::BlockStatement>();
    return block.blockKind == slang::ast::StatementBlockKind::Sequential && empty_task_body(block.body);
  }
  if (stmt.kind == StatementKind::List) {
    for (const auto* child : stmt.as<slang::ast::StatementList>().list) {
      if (!empty_task_body(*child)) {
        return false;
      }
    }
    return true;
  }
  return false;
}
}  // namespace

void Slang_context::lower_statement(const slang::ast::Statement& stmt) {
  switch (stmt.kind) {
    case StatementKind::Empty: return;
    case StatementKind::List : {
      // A `break` ends the CURRENT ITERATION as well as the loop, so everything
      // after it in this list must not run when the break was taken.
      // lower_for_loop's `broken` flag only guards LATER iterations; guard the
      // REMAINDER of this list on the same flag. Without it,
      //   for (i = 0; i < 4; i++) begin  if (stop[i]) break;  acc += d[i];  end
      // still accumulates d[i] in the breaking iteration.
      //
      // `break_flags_.back()` is exactly the flag the Break statement raises
      // (see StatementKind::Break below), and subtree_has_break deliberately
      // does not look inside a nested loop, so the flag and the break always
      // belong to the same loop -- PROVIDED the nearest enclosing loop is the
      // one that owns that flag. It is not when the nearest loop is ROLLED (an
      // LNAST `for`: uPass's func_break already ends the iteration, and the
      // flag on the stack belongs to some OUTER unrolled loop) or when it
      // pushed the "no flag of my own" sentinel (while/repeat/foreach). Guard
      // on neither: `own_brk_flag()` returns the flag only when it is ours.
      const auto& list = stmt.as<slang::ast::StatementList>().list;
      int arms = 0;
      for (size_t i = 0; i < list.size(); ++i) {
        if (!(i > 0 && list[i]->kind == StatementKind::WhileLoop && lower_bounded_while(list[i]->as<slang::ast::WhileLoopStatement>(), *list[i - 1]))) {
          lower_statement(*list[i]);
        }
        const auto* flag = own_brk_flag();
        if (flag != nullptr && i + 1 < list.size() && subtree_has_break(*list[i])) {
          arms += open_flag_guard(*flag);
        }
        // A SystemVerilog `return` ends the inlined function, not merely its
        // current branch. Keep the remainder of every enclosing sequential
        // list behind the per-call returned flag. This models the common
        // package-helper shape `if (...) return A; ...; return Z;`; previously
        // the final return always overwrote the earlier one.
        if (i + 1 < list.size() && returns_early(*list[i])) {
          arms += open_flag_guard(func_returned_flag_);
        }
      }
      while (arms-- > 0) {
        builder_.pop_stmts();
      }
      return;
    }
    case StatementKind::Block: {
      const auto& block = stmt.as<slang::ast::BlockStatement>();
      if (block.blockKind != slang::ast::StatementBlockKind::Sequential) {
        emit_unsupported(stmt.sourceRange, "unsupported-fork", "fork/join blocks are not supported by --reader slang");
        return;
      }
      auto policy = synth_attributes(body_->getCompilation().getAttributes(stmt), 2);
      if (block.blockSymbol) {
        livehd::synth_attr::overlay(policy, synth_attributes(body_->getCompilation().getAttributes(*block.blockSymbol), 2));
      }
      if (!policy.empty()) {
        auto scope = builder_.add_child(Lnast_ntype::create_stmts());
        builder_.push_stmts(scope);
        emit_synth_marker(policy);
        lower_statement(block.body);
        builder_.pop_stmts();
      } else {
        lower_statement(block.body);
      }
      return;
    }
    case StatementKind::ExpressionStatement: {
      const Latch_stores stores(*this);
      const auto& expr = stmt.as<slang::ast::ExpressionStatement>().expr;
      if (!loop_counters_.empty()) {
        const auto* assign = expr.as_if<slang::ast::AssignmentExpression>();
        const auto* unary = expr.as_if<slang::ast::UnaryExpression>();
        const auto* target = assign != nullptr ? &assign->left() : unary != nullptr && slang::ast::OpInfo::isLValue(unary->op) ? &unary->operand() : nullptr;
        if (target != nullptr && step_loop_counter(*target, expr)) {
          return;
        }
      }
      if (expr.kind == slang::ast::ExpressionKind::Assignment) {
        set_pending_loc(stmt.sourceRange);
        lower_assign(expr.as<slang::ast::AssignmentExpression>());
        clear_pending_loc();
        return;
      }
      if (expr.kind == slang::ast::ExpressionKind::Call) {
        const auto& call = expr.as<slang::ast::CallExpression>();
        if (call.isSystemCall()) {
          auto name = call.getSubroutineName();
          // File I/O is simulation-only. Synthesis can drop it, but make the
          // missing side effects visible until simulation lowering supports it.
          if (name == "$fwrite" || name == "$fwriteb" || name == "$fwriteh" || name == "$fwriteo" || name == "$fdisplay" || name == "$fdisplayb"
              || name == "$fdisplayh" || name == "$fdisplayo" || name == "$fflush" || name == "$fclose") {
            emit_warning(
                stmt.sourceRange, "file-io-ignored", "unsupported",
                std::string("simulation-only task '") + std::string(name) + "' is ignored (synthesis semantics); simulation side effects are not implemented");
            return;
          }
          // Keep the existing quiet synthesis behavior for common printers.
          if (name == "$display" || name == "$write" || name == "$monitor" || name == "$strobe" || name == "$time" || name == "$displayb" || name == "$displayh"
              || name == "$displayo" || name == "$dumpfile" || name == "$dumpvars" || name == "$finish" || name == "$stop") {
            return;
          }
          // Run-time severity tasks (IEEE 1800 20.10) only report to the simulator log
          // (and `$fatal` ends the run); they drive no hardware, which is exactly what yosys
          // does with them. The elaboration-time forms (module/generate scope) are handled by
          // slang itself. Say so instead of failing the whole design.
          if (name == "$info" || name == "$warning" || name == "$error" || name == "$fatal") {
            emit_warning(stmt.sourceRange, "severity-task-ignored", "unsupported",
                         std::string("run-time severity task '") + std::string(name) + "' is ignored (synthesis semantics); it reports to the simulator only");
            return;
          }
          emit_unsupported(stmt.sourceRange, "unsupported-system-task",
                           std::string("system task '") + std::string(name) + "' is not supported by --reader slang");
          return;
        }
        const auto* sub = std::get<const slang::ast::SubroutineSymbol*>(call.subroutine);
        if (sub && sub->subroutineKind == slang::ast::SubroutineKind::Task && call.arguments().empty() && sub->getArguments().empty()
            && !sub->flags.has(slang::ast::MethodFlags::DPIImport) && empty_task_body(sub->getBody())) {
          return;
        }
      }
      // void-context expression (e.g. function call statement)
      lower_rvalue(expr);
      return;
    }
    case StatementKind::VariableDeclaration: {
      const Latch_stores stores(*this);
      const auto& vds = stmt.as<slang::ast::VariableDeclStatement>();
      declare_local(vds.symbol);
      if (const auto* init = vds.symbol.getInitializer()) {
        set_pending_loc(stmt.sourceRange);
        // A scalar packed-struct local (`automatic wb_t _GEN = '{...}`, e.g.
        // firtool StageReg `_GEN`/`_GEN_1`) is lowered to per-field leaf nets,
        // so its initializer must write each LEAF — exactly like the continuous
        // `assign x = '{...}` / net-initializer paths (slang_structure.cpp). A
        // whole `create_assign_stmts(_GEN, …)` would write the bundle NAME but
        // leave the leaves (`_GEN.toreg`, …) undriven; a later whole read
        // (`read_struct_whole`, used when the struct is a field value of an
        // outer `'{…, wb_ctrl: _GEN}`) reassembles from those leaves and gets
        // nil/poison. assign_struct_whole splits the literal/expression RHS into
        // the matching per-field leaf stores.
        const Eval_once once(*this);
        const auto release_init = [&]() {
          if (is_tracked(vds.symbol)) {
            builder_.create_assign_stmts(lname_of(drive_symbol(vds.symbol)), drive_bits(lower_drive(*init)));
          }
        };
        if (is_scalar_struct_var(vds.symbol) && assign_struct_whole(vds.symbol, *init)) {
          release_init();
          clear_pending_loc();
          return;
        }
        // Materialize to an integer like lower_assign: a local `reg b = x && y`
        // initializer is an LNAST bool, but the variable is integer-typed, so
        // store 0/1 (else a later integer use, e.g. `b != 0`, fails typecheck).
        auto v = to_int_value(lower_rvalue(*init));
        release_init();
        note_write(vds.symbol, /*nonblocking=*/false, stmt.sourceRange.start());
        builder_.create_assign_stmts(lname_of(vds.symbol), v);
        clear_pending_loc();
      }
      return;
    }
    case StatementKind::Conditional: lower_conditional(stmt.as<slang::ast::ConditionalStatement>()); return;
    case StatementKind::Case       : lower_case(stmt.as<slang::ast::CaseStatement>()); return;
    case StatementKind::ForLoop    : lower_for_loop(stmt.as<slang::ast::ForLoopStatement>()); return;
    case StatementKind::WhileLoop  :
    case StatementKind::DoWhileLoop:
    case StatementKind::RepeatLoop : lower_while_loop(stmt); return;
    case StatementKind::ForeachLoop: lower_foreach(stmt.as<slang::ast::ForeachLoopStatement>()); return;
    case StatementKind::Timed      : {
      const auto& timed = stmt.as<slang::ast::TimedStatement>();
      if (timed.timing.kind == slang::ast::TimingControlKind::Delay) {
        emit_warning(stmt.sourceRange, "delay-ignored", "unsupported", "#delay is ignored (synthesis semantics)");
        lower_statement(timed.stmt);
        return;
      }
      emit_unsupported(stmt.sourceRange, "unsupported-timing", "event controls inside a process body are not supported by --reader slang");
      return;
    }
    case StatementKind::ImmediateAssertion:
      if (!options_.ignore_assertions) {
        lower_immediate_assertion(stmt.as<slang::ast::ImmediateAssertionStatement>());
      }
      return;
    case StatementKind::ConcurrentAssertion:
      if (options_.ignore_assertions) {
        return;
      }
      // Same contract as the module-level form (slang_structure.cpp): lower the
      // per-cycle boolean case, refuse the temporal one LOUDLY. Never drop it —
      // a dropped assume/restrict invents a counterexample, a dropped assert
      // proves nothing at exit 0.
      if (!lower_concurrent_assertion(stmt.as<slang::ast::ConcurrentAssertionStatement>())) {
        emit_unsupported(stmt.sourceRange, "unsupported-property",
                         "a temporal SVA property (|->, |=>, ##N, [*n], sequences) is not supported by "
                         "--reader slang yet");
      }
      return;
    case StatementKind::Return: {
      // Inside an inlined function body, `return expr` assigns the result var.
      if (in_function_call_ && func_ret_sym_ != nullptr) {
        const auto* re = stmt.as<slang::ast::ReturnStatement>().expr;
        if (re != nullptr) {
          set_pending_loc(stmt.sourceRange);
          // A Verilog function returns a bit-vector (`logic`/`bit`/`int`), never
          // a distinct bool: coerce a boolean result (e.g. `return a == b;`) to
          // an integer so the result var is integer-kind. Otherwise a caller's
          // `f(x) != 0` later trips the bool-vs-int comparison type check.
          const Eval_once once(*this);
          auto v = to_int_value(lower_rvalue(*re));
          // A struct-typed return var is declared as a per-field bundle
          // (inline_call -> declare_value_symbol), so a flat whole store would
          // be dead: every read of the result routes through the leaves. Split
          // the value onto the leaves (same as assign_to's NamedValue path);
          // only a non-bundle result var takes the flat assign.
          if (is_tracked(*func_ret_sym_)) {
            builder_.create_assign_stmts(lname_of(drive_symbol(*func_ret_sym_)), drive_bits(lower_drive(*re)));
          }
          const bool saved_nb = current_assign_nonblocking_;
          current_assign_nonblocking_ = false;  // a function-body return is a blocking write
          if (!assign_struct_whole_value(*func_ret_sym_, v, stmt.sourceRange.start())) {
            note_write(*func_ret_sym_, /*nonblocking=*/false, stmt.sourceRange.start());
            if (const auto result = lname_of(*func_ret_sym_); v != result) {  // `return f;` in f: it has the value
              builder_.create_assign_stmts(result, v);
            }
          }
          current_assign_nonblocking_ = saved_nb;
          clear_pending_loc();
        }
        if (!func_returned_flag_.empty()) {
          builder_.create_assign_stmts(func_returned_flag_, "1");
        }
        return;
      }
      emit_unsupported(stmt.sourceRange, "unsupported-jump",
                       std::string(slang::ast::toString(stmt.kind)) + " is not supported in this context by --reader slang");
      return;
    }
    case StatementKind::Break:
      // A ROLLED loop (an LNAST `for`) carries the break as a marker node and
      // uPass lowers it to `loop_exec = false; loop_next_active = false` — the
      // real semantics, including "the rest of THIS iteration does not run",
      // which the unrolled `broken`-flag form below can only approximate.
      if (!loop_rolled_.empty() && loop_rolled_.back()) {
        emit_loop_marker(Lnast_ntype::create_func_break());
        return;
      }
      // Inside an unrolled loop whose body contains a break, the loop set up a
      // `broken` flag and guards every iteration on it (see lower_for_loop);
      // the break itself just raises the flag. It sits wherever it was written
      // — typically an `if` arm — so the raise inherits that condition, which
      // is exactly the priority-select semantics ("first match wins").
      //
      // own_brk_flag() is null when the NEAREST loop is not the flag's owner (a
      // while/repeat/foreach pushed the sentinel): raising an OUTER loop's flag
      // there would terminate the wrong loop, so refuse instead.
      if (const auto* flag = own_brk_flag(); flag != nullptr) {
        builder_.create_assign_stmts(*flag, "1");
        return;
      }
      emit_unsupported(stmt.sourceRange, "unsupported-jump",
                       std::string(slang::ast::toString(stmt.kind)) + " is not supported in this context by --reader slang");
      return;
    case StatementKind::Continue:
      // A ROLLED loop gets it for free: uPass lowers the marker to
      // `loop_exec = false` WITHOUT clearing loop_next_active, so this
      // iteration stops and every later one still runs.
      if (!loop_rolled_.empty() && loop_rolled_.back()) {
        emit_loop_marker(Lnast_ntype::create_func_continue());
        return;
      }
      // Unrolled, `continue` skips the REST of one iteration, which needs a
      // per-iteration flag rather than the loop-wide one break uses. Not
      // implemented — refuse rather than lower it as a break, which would
      // silently drop every later iteration.
      emit_unsupported(stmt.sourceRange, "unsupported-jump",
                       std::string(slang::ast::toString(stmt.kind)) + " is not supported in this context by --reader slang");
      return;
    default:
      emit_unsupported(stmt.sourceRange, "unsupported-statement",
                       std::string("statement kind '") + std::string(slang::ast::toString(stmt.kind)) + "' is not supported by --reader slang yet");
  }
}

// A SystemVerilog IMMEDIATE assertion becomes a design obligation, the same
// LNAST `cassert` node a Pyrope `assert` produces — tolg materializes it as an
// `fproperty` Sub, pass.formal proves what it can and cgen emits a runtime
// check for the rest.
//
// This used to be dropped on the floor ("synthesis ignores immediate
// assertions"), silently: a design whose every property was an immediate assert
// verified as `no assert/assert_always obligations found` — a run that proves
// nothing while exiting 0. riscv-formal's generated checks are exactly that
// shape (48 immediate asserts in one testbench), so the drop was the difference
// between checking a RISC-V core and checking nothing.
//
// `assume` is a hypothesis (prove-then-use, per the fcore contract), so it
// carries the `__fkind__assume` sentinel the Pyrope front-end uses. `cover` is
// a coverage COUNT, not an obligation, and there is nothing to prove — it stays
// ignored, but says so.
void Slang_context::lower_immediate_assertion(const slang::ast::ImmediateAssertionStatement& stmt) {
  using slang::ast::AssertionKind;

  if (stmt.assertionKind == AssertionKind::CoverProperty || stmt.assertionKind == AssertionKind::CoverSequence) {
    emit_warning(stmt.sourceRange, "cover-ignored", "unsupported", "immediate cover is a count, not an obligation — ignored");
    return;
  }
  // A DEFERRED assertion (`assert #0` / `assert final`) fires in the observed/
  // final simulation region, after glitches settle. That is a simulation-time
  // semantics this static obligation cannot reproduce, so refuse it rather than
  // prove something subtly different.
  if (stmt.isDeferred) {
    emit_warning(stmt.sourceRange, "deferred-assertion-ignored", "unsupported", "deferred assertion (#0 / final) has simulation-region semantics — ignored");
    return;
  }

  set_pending_loc(stmt.sourceRange);
  // `booleanize`: pyrope keeps bool and int apart and a cassert condition is a
  // bool, but `assert(flag)` over a 1-bit net lowers to an integer.
  auto cond = booleanize(lower_rvalue(stmt.cond));
  if (const auto it = edge_assert_fail_.find(&stmt); it != edge_assert_fail_.end()) {
    const auto failure = builder_.create_bit_not_stmts(to_int_value(cond), 1);
    builder_.create_assign_stmts(it->second, builder_.create_bit_or_stmts({it->second, failure}));
    clear_pending_loc();
    return;
  }
  auto idx = builder_.add_child(Lnast_ntype::create_cassert());
  builder_.add_value_child_pub(idx, cond);
  if (stmt.assertionKind == AssertionKind::Assume) {
    // UNQUOTED sentinel, matching prp2lnast: a user message is always a string
    // const, so this can never collide with one.
    //
    // NOCHECK: a SystemVerilog `assume` is an environment constraint, and SV
    // has no `assume_nocheck` spelling to opt into. Lowering it to a CHECKED
    // assume refutes every constraint over a free input and then discards it,
    // so the assert it was meant to support fails. Still disclosed as
    // UNCHECKED in the verdict.
    builder_.add_child(idx, Lnast_node::create_const("__fkind__assume_nocheck"));
  }
  clear_pending_loc();
}

// A CONCURRENT assertion — `assert/assume/restrict/cover property (...)`, either
// at module level or inside a process. slang models the module-level form as an
// implicit `always` block whose body is this statement.
//
// These used to be dropped with a warning and nothing else, and for `assume` /
// `restrict` that is not merely incomplete, it is ACTIVELY MISLEADING: the
// hypothesis vanishes, the environment stays unconstrained, and a property that
// is true under the restriction gets a COUNTEREXAMPLE that cannot happen. A
// user then debugs a trace the design can never produce. `assert property` had
// the mirror-image problem the immediate form used to have — the run proves
// nothing and exits 0.
//
// What is lowered here is the per-cycle BOOLEAN case: a property that unwraps,
// through its clocking event and an optional `disable iff`, to a plain
// expression with no sequence repetition. That is exactly an immediate
// assert/assume evaluated every clock, so it reuses that path. `disable iff (d)`
// becomes an implication — the claim is only made when d is low.
//
// Anything with real temporal structure (`|->`, `|=>`, `##N`, `[*n]`,
// sequences) returns false so the caller REFUSES it. The engine does have the
// machinery for those (past/rose/eventually/always over a bounded window, see
// lhd_kernel_formal.cpp), but it is not wired to SVA property operators yet,
// and a silent drop is the one outcome that must not happen.
bool Slang_context::lower_concurrent_assertion(const slang::ast::ConcurrentAssertionStatement& stmt) {
  using slang::ast::AssertionExprKind;
  using slang::ast::AssertionKind;

  if (stmt.assertionKind == AssertionKind::CoverProperty || stmt.assertionKind == AssertionKind::CoverSequence) {
    emit_warning(stmt.sourceRange, "cover-ignored", "unsupported", "concurrent cover is a count, not an obligation — ignored");
    return true;
  }

  // Unwrap the clocking event and any `disable iff`, collecting the disable
  // conditions on the way down.
  const slang::ast::AssertionExpr* spec = &stmt.propertySpec;
  std::vector<const slang::ast::Expression*> disables;
  for (bool peeled = true; peeled;) {
    peeled = false;
    if (spec->kind == AssertionExprKind::Clocking) {
      spec = &spec->as<slang::ast::ClockingAssertionExpr>().expr;
      peeled = true;
    } else if (spec->kind == AssertionExprKind::DisableIff) {
      const auto& d = spec->as<slang::ast::DisableIffAssertionExpr>();
      disables.push_back(&d.condition);
      spec = &d.expr;
      peeled = true;
    }
  }
  // A boolean operand: a plain expression with no `[*n]`.
  auto as_bool = [](const slang::ast::AssertionExpr& e) -> const slang::ast::Expression* {
    if (e.kind != AssertionExprKind::Simple) {
      return nullptr;
    }
    const auto& s = e.as<slang::ast::SimpleAssertionExpr>();
    return s.repetition.has_value() ? nullptr : &s.expr;
  };
  // `a |-> b` with boolean a and b is same-cycle, so it is `!a || b`.
  const slang::ast::Expression* ante = nullptr;
  const slang::ast::Expression* body = as_bool(*spec);
  if (spec->kind == AssertionExprKind::Binary) {
    const auto& bin = spec->as<slang::ast::BinaryAssertionExpr>();
    if (bin.op == slang::ast::BinaryAssertionOperator::OverlappedImplication) {
      ante = as_bool(bin.left);
      body = ante ? as_bool(bin.right) : nullptr;
    }
  }
  if (body == nullptr) {
    return false;  // sequence / `|=>` / delay — caller refuses
  }

  set_pending_loc(stmt.sourceRange);
  auto cond = booleanize(lower_rvalue(*body));
  if (ante != nullptr) {
    auto not_a = mark_bool(builder_.create_log_not_stmts(booleanize(lower_rvalue(*ante))));
    cond = mark_bool(builder_.create_log_or_stmts(not_a, cond));
  }
  // `disable iff (d)` : the obligation is `!d implies cond`, spelled as the
  // disjunction so it reuses the ordinary boolean path. `!d implies cond` is
  // `!(!d) || cond`, i.e. `d || cond` -- the implication ALREADY supplies the
  // negation, so `d` goes in as it stands.
  //
  // This used to or in `!d`, which is `d implies cond`: the exact inverse. It
  // asserted the property WHILE the disable condition held and discharged it
  // once the condition cleared, so a `disable iff (rst)` property was checked
  // only during reset. That both false-refutes (the probe in lhdverif's
  // assert_concurrent, refuted at cycle 2 on a design that satisfies it) and,
  // worse, passes VACUOUSLY on any design whose reset state happens to satisfy
  // the claim, while never once checking the behaviour the property is about.
  for (const auto* d : disables) {
    // The result is a BOOL and must be registered as such: pyrope keeps bool
    // and int apart, and an unmarked temp would be re-booleanized as an integer.
    auto dis = booleanize(lower_rvalue(*d));
    cond = mark_bool(builder_.create_log_or_stmts(dis, cond));
  }
  auto idx = builder_.add_child(Lnast_ntype::create_cassert());
  builder_.add_value_child_pub(idx, cond);
  if (stmt.assertionKind == AssertionKind::Assume || stmt.assertionKind == AssertionKind::Restrict) {
    // `restrict` only constrains formal; simulation ignores it. Both are
    // environment constraints, and SV cannot spell `assume_nocheck`, so a
    // CHECKED assume would refute over free inputs and be dropped.
    builder_.add_child(idx, Lnast_node::create_const("__fkind__assume_nocheck"));
  }
  // The statement label (`name: assert property ...`) is the message: a name
  // that survives edits elsewhere in the file, unlike the line number.
  if (stmt.syntax != nullptr && slang::syntax::StatementSyntax::isKind(stmt.syntax->kind)) {
    const auto* lbl = stmt.syntax->as<slang::syntax::StatementSyntax>().label;
    if (lbl != nullptr && !lbl->name.valueText().empty()) {
      builder_.add_child(idx, Lnast_node::create_const("'" + std::string{lbl->name.valueText()} + "'"));
    }
  }
  clear_pending_loc();
  return true;
}

// The arm that a condition list picks whatever its runtime operands are
// (`en && 0`), or nullopt. An x/z guard deliberately stays runtime-lowered so
// the poison propagates instead of an arm being silently deleted.
std::optional<bool> Slang_context::const_cond_value(const slang::ast::ConditionalStatement& stmt) {
  for (const auto& c : stmt.conditions) {
    const auto value = c.pattern == nullptr ? known_condition(*c.expr) : std::nullopt;
    if (!value || !*value) {
      return value;
    }
  }
  return true;
}

void Slang_context::lower_conditional(const slang::ast::ConditionalStatement& stmt) {
  // Patterns are unsupported — check before anything else has side effects.
  for (const auto& c : stmt.conditions) {
    if (c.pattern != nullptr) {
      emit_unsupported(stmt.sourceRange, "unsupported-pattern", "if-statement match patterns are not supported");
      return;
    }
  }

  // A guard that is already DECIDED at elaboration time: lower only the live
  // arm, inline, with no `if` node and no dead arm. IEEE 1800 12.4 — a false
  // `if` never executes its then-branch, so elaborating that branch into
  // hardware is wrong no matter what it contains. This mirrors what LiveHD
  // already does for dead GENERATE branches (`gen.isUninstantiated`).
  //
  // It also has to happen BEFORE the lower_rvalue() below, which has side
  // effects (emits LNAST, declares symbols, records dependency reads).
  //
  // The motivating shape: `localparam STEP = 0; if (STEP != 0) for (i=0;i<8;i=i+STEP) ...`
  // The loop can never run, but the unroller does not know that and a ZERO step
  // never terminates, so it burned the whole per-process unroll budget and
  // reported a misleading "loop unroll limit exhausted" on legal code.
  if (const auto known = const_cond_value(stmt); known.has_value()) {
    if (const slang::ast::Statement* live = *known ? &stmt.ifTrue : stmt.ifFalse; live != nullptr) {
      lower_statement(*live);
    }
    return;
  }

  // Fold the &&& conditions.
  std::string cond;
  for (const auto& c : stmt.conditions) {
    auto v = booleanize(lower_rvalue(*c.expr));
    cond = cond.empty() ? v : builder_.create_log_and_stmts(cond, v);
  }

  set_pending_loc(stmt.sourceRange);
  auto if_nid = builder_.create_if_stmt(false);
  clear_pending_loc();
  builder_.add_if_cond(if_nid, cond);

  auto then_stmts = builder_.add_if_stmts(if_nid);
  builder_.push_stmts(then_stmts);
  lower_statement(stmt.ifTrue);
  builder_.pop_stmts();

  if (stmt.ifFalse != nullptr) {
    // If the THEN lowered to NOTHING (an empty `begin end`, or a dropped
    // `q <= q` self-assign hold), an `if(cond){}else{X}` leaves an
    // empty-then branch that downstream mishandles: constprop collapses it to
    // `if(cond){X}` (losing the negation) and tolg drops the guard entirely —
    // both flip the effective condition (LEC mismatch, e.g. SoomRV FIFO). Emit
    // the else as a negated then-only `if(!cond){X}` instead; the harmless
    // empty `if(cond){}` is DCE'd. (`cond` is a bool from booleanize.)
    const bool then_empty = builder_.lnast->get_first_child(then_stmts).is_invalid();
    if (then_empty) {
      auto neg = mark_bool(builder_.create_log_not_stmts(cond));
      set_pending_loc(stmt.sourceRange);
      auto neg_if = builder_.create_if_stmt(false);
      clear_pending_loc();
      builder_.add_if_cond(neg_if, neg);
      auto neg_then = builder_.add_if_stmts(neg_if);
      builder_.push_stmts(neg_then);
      lower_statement(*stmt.ifFalse);
      builder_.pop_stmts();
    } else {
      auto else_stmts = builder_.add_if_stmts(if_nid);
      builder_.push_stmts(else_stmts);
      lower_statement(*stmt.ifFalse);
      builder_.pop_stmts();
    }
  }
}

bool Slang_context::has_wildcard_digit(const slang::ast::Expression& item, Pattern_kind kind) {
  using slang::ast::ExpressionKind;
  if (auto cv = try_eval(item); cv && cv->isInteger()) {
    const auto& sv = cv->integer();
    for (int32_t i = 0; sv.hasUnknown() && i < static_cast<int32_t>(sv.getBitWidth()); ++i) {
      if (sv[i].isUnknown() && (kind != Pattern_kind::casez || sv[i].value == slang::logic_t::Z_VALUE)) {
        return true;
      }
    }
    return false;
  }
  switch (item.kind) {
    case ExpressionKind::Concatenation: {
      const auto operands = item.as<slang::ast::ConcatenationExpression>().operands();
      return std::any_of(operands.begin(), operands.end(), [&](const auto* op) { return has_wildcard_digit(*op, kind); });
    }
    case ExpressionKind::Replication  : return has_wildcard_digit(item.as<slang::ast::ReplicationExpression>().concat(), kind);
    case ExpressionKind::Conversion   : return has_wildcard_digit(item.as<slang::ast::ConversionExpression>().operand(), kind);
    case ExpressionKind::ConditionalOp: {
      const auto& cond = item.as<slang::ast::ConditionalExpression>();
      return has_wildcard_digit(cond.left(), kind) || has_wildcard_digit(cond.right(), kind);
    }
    default: return false;  // every other operator computes known bits or `?`, never a pattern digit
  }
}

Slang_context::Pattern_kind Slang_context::pattern_kind(slang::ast::CaseStatementCondition cond) {
  using slang::ast::CaseStatementCondition;
  switch (cond) {
    case CaseStatementCondition::WildcardJustZ: return Pattern_kind::casez;
    case CaseStatementCondition::WildcardXOrZ : return Pattern_kind::casex;
    case CaseStatementCondition::Inside       : return Pattern_kind::inside;
    case CaseStatementCondition::Normal       : break;
  }
  return Pattern_kind::plain;
}

Slang_context::Bit_pattern Slang_context::bit_pattern(const slang::SVInt& sv, int sel_bits, Pattern_kind kind, bool two_state_sel) {
  const int nbits = static_cast<int>(sv.getBitWidth());
  Bit_pattern p;
  p.bits = std::max(nbits, sel_bits);
  const auto words = static_cast<size_t>((p.bits + 63) / 64);
  p.care.assign(words, 0);
  p.val.assign(words, 0);
  p.released.assign(words, 0);
  for (int i = 0; i < p.bits; ++i) {
    const auto word = static_cast<size_t>(i / 64);
    const auto bit = uint64_t{1} << (i % 64);
    if (i >= nbits) {
      p.care[word] |= bit;
      continue;
    }
    const auto digit = sv[i];
    if (!digit.isUnknown()) {
      p.care[word] |= bit;
      if (digit.value != 0) {
        p.val[word] |= bit;
      }
      continue;
    }
    const bool is_z = digit.value == slang::logic_t::Z_VALUE;
    if (kind == Pattern_kind::casex || kind == Pattern_kind::inside || (kind == Pattern_kind::casez && is_z)) {
      continue;  // wildcard digit
    }
    if (!two_state_sel && is_z == (kind == Pattern_kind::plain)) {
      p.released[word] |= bit;  // a z digit, or an x digit of casez: only the wildcard of a released bit matches it
    } else {
      p.never = true;
    }
  }
  return p;
}

std::string Slang_context::words_text(const std::vector<uint64_t>& words) {
  size_t top = words.size();
  while (top > 1 && words[top - 1] == 0) {
    --top;
  }
  if (top <= 1) {
    return std::to_string(words.empty() ? 0 : words[0]);
  }
  std::string text = absl::StrCat("0x", absl::Hex(words[top - 1]));
  for (size_t i = top - 1; i-- > 0;) {
    absl::StrAppend(&text, absl::Hex(words[i], absl::kZeroPad16));
  }
  return text;
}

std::string Slang_context::match_pattern(const std::string& sel, const Tinfo& si, const Bit_pattern& p, Pattern_kind kind, const std::string& drive) {
  if (p.never) {
    return case_never_match();
  }
  auto sp = to_pattern(sel, si.bits, si.is_signed);
  auto care = words_text(p.care);
  if (drive.empty()) {
    return mark_bool(builder_.create_eq_stmts(builder_.create_bit_and_stmts(sp, care), words_text(p.val)));
  }
  if (kind == Pattern_kind::casez || kind == Pattern_kind::casex) {
    // A released selector bit is a wildcard. The bits above the selector are zeros, never released.
    std::vector<uint64_t> above(p.care.size(), 0);
    for (int i = si.bits; i < p.bits; ++i) {
      above[static_cast<size_t>(i / 64)] |= uint64_t{1} << (i % 64);
    }
    auto driven = p.bits > si.bits ? builder_.create_bit_or_stmts({drive, words_text(above)}) : drive;
    auto differ = builder_.create_bit_and_stmts(builder_.create_bit_xor_stmts(sp, words_text(p.val)), care);
    if (std::ranges::any_of(p.released, [](uint64_t w) { return w != 0; })) {
      differ = builder_.create_bit_or_stmts({differ, words_text(p.released)});
    }
    return mark_bool(builder_.create_eq_stmts(builder_.create_bit_and_stmts(differ, driven), "0"));
  }
  // Compared literally: a known digit needs a driven bit, a z digit a released one. Testing the mask first keeps
  // the unknown value of a released bit out of the result.
  std::vector<uint64_t> tested(p.care.size(), 0), expected(p.care.size(), 0);
  for (int i = 0; i < si.bits; ++i) {
    const auto word = static_cast<size_t>(i / 64);
    const auto bit = uint64_t{1} << (i % 64);
    tested[word] |= (p.care[word] | p.released[word]) & bit;
    expected[word] |= p.care[word] & bit;
  }
  auto driven = mark_bool(builder_.create_eq_stmts(builder_.create_bit_and_stmts(drive, words_text(tested)), words_text(expected)));
  auto equal = mark_bool(builder_.create_eq_stmts(builder_.create_bit_and_stmts(sp, care), words_text(p.val)));
  return mark_bool(builder_.create_log_and_stmts(driven, equal));
}

bool Slang_context::const_pattern_match(const slang::SVInt& sel, const slang::SVInt& item, Pattern_kind kind) {
  switch (kind) {
    case Pattern_kind::plain : return exactlyEqual(sel, item);
    case Pattern_kind::casez : return caseZWildcardEqual(sel, item);
    case Pattern_kind::casex : return caseXWildcardEqual(sel, item);
    case Pattern_kind::inside: return static_cast<bool>(condWildcardEqual(sel, item));
  }
  return false;
}

// Build the per-item match condition for a case arm expression. `sel` is the
// lowered selector, `si` its type info.
std::string Slang_context::case_item_match(const std::string& sel, const Tinfo& si, const slang::ast::Expression& item,
                                           slang::ast::CaseStatementCondition cond_kind, const std::string& drive) {
  // `case (x) inside { ..., [lo:hi], ... }`: a range item matches when
  // lo <= x <= hi (inclusive). Only appears under the Inside condition.
  if (item.kind == slang::ast::ExpressionKind::ValueRange) {
    const auto& vr = item.as<slang::ast::ValueRangeExpression>();
    if (vr.rangeKind != slang::ast::ValueRangeKind::Simple) {
      emit_unsupported(item.sourceRange, "unsupported-case-inside", "tolerance ranges ([a +/- b]) in case-inside are not supported by --reader slang");
      return "0";
    }
    auto lo = to_int_value(lower_rvalue(vr.left()));
    auto hi = to_int_value(lower_rvalue(vr.right()));
    auto ge = builder_.create_ge_stmts(sel, lo);
    auto le = builder_.create_le_stmts(sel, hi);
    return mark_bool(builder_.create_log_and_stmts(ge, le));
  }

  const auto kind = pattern_kind(cond_kind);
  auto cv = try_eval(item);
  const bool constant = cv && cv->isInteger();
  if (constant && (cv->integer().hasUnknown() || !drive.empty())) {
    const auto p = bit_pattern(cv->integer(), si.bits, kind, drive.empty());
    if (p.never) {
      if (kind == Pattern_kind::casez) {
        emit_warning(item.sourceRange, "casez-x-item", "comptime", "x bits in a casez item never match (two-state)");
      } else {
        emit_warning(item.sourceRange, "case-xz-item", "comptime", "a case item with x or z bits never matches (two-state)",
                     "use casez, or `case ... inside`, for a pattern with don't-care bits");
      }
    }
    return match_pattern(sel, si, p, kind, drive);
  }
  if (!constant && has_wildcard_digit(item, kind)) {
    // An item with x or z digits that does not fold (`{1'b?, sig}`): these digits are only known per value, and
    // the plain `==` below would compare them as `?` (an unknown, not a don't-care).
    emit_unsupported(item.sourceRange, kind == Pattern_kind::casez || kind == Pattern_kind::casex ? "casez-nonconst-wildcard" : "case-nonconst-xz",
                     kind == Pattern_kind::casez || kind == Pattern_kind::casex
                         ? "a casez/casex item with wildcard bits must be a constant expression for --reader slang"
                         : "a case item with x or z bits must be a constant expression for --reader slang",
                     "split the item: compare the runtime part with `==` and drop the wildcard bits");
    return case_never_match();
  }

  // to_int_value: a case ITEM may lower to a boolean (`case (1'b1) a || b:` --
  // the one-hot idiom every Verilog CPU uses), while the selector is an integer.
  // Verilog compares 1-bit values here; Pyrope's `==` has no implicit bool/int
  // conversion, so without this the arm dies as `type-mismatch-eq` ("<const>:
  // integer vs %N:boolean"). Integers pass through unchanged, so this is a no-op
  // for the ordinary `case (x) 3:` shape. Same idiom as the `inside` operator
  // (slang_expr.cpp).
  const Eval_once once(*this);
  auto value = to_int_value(lower_rvalue(item));
  const auto released = kind == Pattern_kind::inside ? slang_release::Drive::ones(si.bits) : lower_drive(item);
  if (drive.empty() && released.full()) {
    return builder_.create_eq_stmts(sel, value);
  }
  return released_match(sel, si, drive.empty() ? slang_release::Drive::ones(si.bits) : mask_drive(si.bits, drive), value, tinfo(*item.type), released, kind);
}

namespace {
// One case item as a cube over the selector bits: 0, 1 or -1 (don't care).
using Case_cube = std::vector<int8_t>;

// Tautology check on a cube list (the unate-recursive paradigm): do the cubes
// cover every value of `width` bits? Splits on the most-specified bit and
// recurses into both cofactors. `budget` bounds the recursion; running out
// answers false (not proven exhaustive), which only costs a latch/priority
// fallback, never correctness.
bool case_cubes_cover(const std::vector<Case_cube>& cubes, size_t width, int& budget) {
  if (--budget < 0 || cubes.empty()) {
    return false;
  }
  std::vector<int> specified(width, 0);
  for (const auto& c : cubes) {
    bool all_dc = true;
    for (size_t i = 0; i < width; ++i) {
      if (c[i] >= 0) {
        all_dc = false;
        ++specified[i];
      }
    }
    if (all_dc) {
      return true;
    }
  }
  size_t split = 0;
  for (size_t i = 1; i < width; ++i) {
    if (specified[i] > specified[split]) {
      split = i;
    }
  }
  for (int8_t b = 0; b < 2; ++b) {
    std::vector<Case_cube> sub;
    for (const auto& c : cubes) {
      if (c[split] < 0 || c[split] == b) {
        sub.push_back(c);
        sub.back()[split] = -1;
      }
    }
    if (!case_cubes_cover(sub, width, budget)) {
      return false;
    }
  }
  return true;
}
}  // namespace

bool Slang_context::case_is_exhaustive(const slang::ast::CaseStatement& stmt) {
  // Coverage of the 2-state selector space by constant items, with the pattern case_item_match lowers. An item
  // that never matches a 2-state selector covers nothing; a range of `case inside` is not analyzed.
  if (auto sel = try_eval(stmt.expr); sel && sel->isInteger() && sel->integer().hasUnknown()) {
    return false;  // lower_case decides the arms of a constant selector with x or z digits
  }
  const auto kind = pattern_kind(stmt.condition);
  // Unsized case items can widen a small unsigned selector to 32 bits.
  // Its value domain still comes from the original selector, not that width.
  const auto* selector = &stmt.expr;
  while (selector->kind == slang::ast::ExpressionKind::Conversion) {
    const auto& conv = selector->as<slang::ast::ConversionExpression>();
    if (!conv.isImplicit() || !conv.operand().type->isIntegral() || conv.operand().type->isSigned()
        || conv.operand().type->getBitWidth() > selector->type->getBitWidth()) {
      break;
    }
    selector = &conv.operand();
  }
  if (!selector->type->isIntegral() || !stmt.expr.type->isIntegral()) {
    return false;
  }
  const size_t bits = selector->type->getBitWidth();
  const size_t wbits = stmt.expr.type->getBitWidth();  // compare width (items and the widened selector)
  if (bits == 0 || wbits < bits || (selector->type->isSigned() && wbits != bits)) {
    return false;
  }
  std::vector<Case_cube> cubes;
  for (const auto& group : stmt.items) {
    for (const auto* item : group.expressions) {
      if (item->kind == slang::ast::ExpressionKind::ValueRange) {
        return false;
      }
      auto cv = try_eval(*item);
      if (!cv || !cv->isInteger()) {
        return false;
      }
      const auto p = bit_pattern(cv->integer(), static_cast<int>(wbits), kind);
      bool never = p.never;
      Case_cube cube(bits, -1);
      for (size_t i = 0; i < static_cast<size_t>(p.bits) && !never; ++i) {
        const bool care = (p.care[i / 64] >> (i % 64) & 1) != 0;
        const bool one = (p.val[i / 64] >> (i % 64) & 1) != 0;
        if (i < bits) {
          cube[i] = !care ? -1 : one ? 1 : 0;
        } else if (one) {
          never = true;  // the selector's bits above its own width are always 0
        }
      }
      if (never) {
        continue;
      }
      cubes.push_back(std::move(cube));
    }
  }
  int budget = 1 << 16;
  return case_cubes_cover(cubes, bits, budget);
}

void Slang_context::lower_case(const slang::ast::CaseStatement& stmt) {
  using slang::ast::UniquePriorityCheck;

  if (const auto arm = known_case_arm(stmt)) {
    if (*arm != nullptr) {
      lower_statement(**arm);
    }
    return;
  }
  auto si = tinfo(*stmt.expr.type);
  // to_int_value for the mirror shape `case (a || b) 1'b1:` — a boolean selector
  // against integer items. No-op when the selector is already an integer.
  std::string sel;
  // A selector that can release: `inside` ignores it, any other case looks at its drive.
  slang_release::Drive sel_drive = slang_release::Drive::ones(si.bits);
  {
    const Eval_once once(*this);
    sel = to_int_value(lower_rvalue(stmt.expr));
    if (stmt.condition != slang::ast::CaseStatementCondition::Inside) {
      sel_drive = lower_drive(stmt.expr);
    }
  }
  const bool sel_released = !sel_drive.full();

  // Decide if/unique_if. unique/unique0 declare the arms disjoint; plain
  // `case` with all-constant pairwise-disjoint items is provably disjoint and
  // also lowers to unique_if (-> one Hotmux). Anything else keeps priority
  // (first-match) semantics as a flat if/elif chain.
  //
  // Coverage ("do the arms span every selector value") is a SEPARATE question,
  // answered by case_is_exhaustive — which the latch analysis in
  // slang_structure.cpp shares. A missing `default` is then unreachable, so an
  // else assigning don't-care is behavior-preserving and stops an `always @*`
  // from inferring a latch.
  std::optional<slang::SVInt> xz_sel;  // a constant selector with x or z digits: its arms are decided here
  if (auto cv = try_eval(stmt.expr); cv && cv->isInteger() && cv->integer().hasUnknown()) {
    xz_sel = cv->integer();
  }
  const bool unique_declared = stmt.check == UniquePriorityCheck::Unique || stmt.check == UniquePriorityCheck::Unique0;
  bool unique = unique_declared;
  // A plain `case` without a default holds the variables when the selector is released.
  const bool exhaustive = (!sel_released || stmt.condition != slang::ast::CaseStatementCondition::Normal) && case_is_exhaustive(stmt);
  {
    std::vector<Bit_pattern> seen;
    bool all_const = true;
    bool disjoint = true;
    for (const auto& group : stmt.items) {
      for (const auto* item : group.expressions) {
        auto cv = try_eval(*item);
        if (!cv || !cv->isInteger() || xz_sel) {
          all_const = false;
          break;
        }
        auto p = bit_pattern(cv->integer(), si.bits, pattern_kind(stmt.condition), !sel_released);
        if (p.never) {
          continue;
        }
        for (const auto& other : seen) {
          bool differ = false;
          for (size_t w = 0; w < std::min(p.care.size(), other.care.size()) && !differ; ++w) {
            differ = (((p.val[w] ^ other.val[w]) & p.care[w] & other.care[w]) | (p.care[w] & other.released[w]) | (p.released[w] & other.care[w])) != 0;
          }
          if (!differ) {
            disjoint = false;
            break;
          }
        }
        if (!disjoint) {
          break;
        }
        seen.emplace_back(std::move(p));
      }
      if (!all_const || !disjoint) {
        break;
      }
    }
    // A released casez or casex selector bit matches every item.
    unique = unique_declared || (all_const && disjoint && (!sel_released || stmt.condition == slang::ast::CaseStatementCondition::Normal));
  }

  // Pre-compute every arm's match condition BEFORE the if node. A `uif`
  // references all arm conditions in its header, so (exactly like
  // lower_conditional) their defining statements must precede the if — else
  // tolg meets a forward ref, wires nil, and the Hotmux selector folds to a
  // non-const that trips cprop's `is_just_i64` assertion.
  const auto drive = sel_released ? drive_bits(sel_drive) : std::string{};
  std::vector<std::string> arm_conds;
  arm_conds.reserve(stmt.items.size());
  for (const auto& group : stmt.items) {
    std::string arm_cond;
    for (const auto* item : group.expressions) {
      std::string m;
      if (auto cv = xz_sel ? try_eval(*item) : std::nullopt; cv && cv->isInteger()) {
        m = mark_bool(builder_.create_eq_stmts(const_pattern_match(*xz_sel, cv->integer(), pattern_kind(stmt.condition)) ? "1" : "0", "1"));
      } else {
        m = case_item_match(sel, si, *item, stmt.condition, drive);
      }
      arm_cond = arm_cond.empty() ? m : builder_.create_log_or_stmts(arm_cond, m);
    }
    arm_conds.emplace_back(std::move(arm_cond));
  }

  if (arm_conds.empty() && stmt.defaultCase != nullptr) {
    lower_statement(*stmt.defaultCase);
    return;
  }

  set_pending_loc(stmt.sourceRange);
  auto if_nid = builder_.create_if_stmt(unique);
  clear_pending_loc();

  size_t ai = 0;
  for (const auto& group : stmt.items) {
    const auto& arm_cond = arm_conds[ai++];
    if (arm_cond.empty()) {
      continue;
    }
    builder_.add_if_cond(if_nid, arm_cond);
    auto arm_stmts = builder_.add_if_stmts(if_nid);
    builder_.push_stmts(arm_stmts);
    lower_statement(*group.stmt);
    builder_.pop_stmts();
  }

  if (stmt.defaultCase != nullptr) {
    auto else_stmts = builder_.add_if_stmts(if_nid);
    builder_.push_stmts(else_stmts);
    lower_statement(*stmt.defaultCase);
    builder_.pop_stmts();
  } else if (has_full_case_attr(stmt) || exhaustive) {
    emit_full_case_else(stmt, if_nid);
  } else if (unique) {
    // unique_if requires the else arm; an empty one keeps prior values.
    builder_.add_if_stmts(if_nid);
  }
}

bool Slang_context::has_full_case_attr(const slang::ast::Statement& stmt) const {
  if (body_ == nullptr) {
    return false;
  }
  for (const auto* attr : body_->getCompilation().getAttributes(stmt)) {
    // `(* full_case *)` is the bare-name form (value 1); `(* full_case = 0 *)`
    // explicitly opts out, so honor the value when one is given.
    if (attr->name == "full_case") {
      auto cv = attr->getValue();
      return !cv.isInteger() || cv.isTrue();
    }
  }
  return false;
}

namespace {
// The variables a case arm writes. Same shape as slang_structure.cpp's
// Write_collector (file-local there). Struct writes also retain their lvalues
// and assignment style so the implicit default can update individual fields.
// Insertion ORDER is kept: the emitted else arm must be deterministic
// (//inou/slang:slang_emit_determinism).
struct Fullcase_write_collector : public slang::ast::ASTVisitor<Fullcase_write_collector, slang::ast::VisitFlags::AllGood> {
  struct Struct_write {
    const slang::ast::ValueSymbol* symbol;
    const slang::ast::Expression* lhs;
    bool nonblocking;
  };
  std::vector<const slang::ast::ValueSymbol*> order;
  absl::flat_hash_set<const slang::ast::ValueSymbol*> seen;
  std::vector<Struct_write> struct_writes;

  void note(const slang::ast::Expression& lhs, bool nonblocking = false) {
    if (lhs.kind == slang::ast::ExpressionKind::Concatenation) {
      for (const auto* op : lhs.as<slang::ast::ConcatenationExpression>().operands()) {
        note(*op, nonblocking);
      }
      return;
    }
    const auto* e = &lhs;
    while (true) {
      if (e->kind == slang::ast::ExpressionKind::ElementSelect) {
        e = &e->as<slang::ast::ElementSelectExpression>().value();
      } else if (e->kind == slang::ast::ExpressionKind::RangeSelect) {
        e = &e->as<slang::ast::RangeSelectExpression>().value();
      } else if (e->kind == slang::ast::ExpressionKind::MemberAccess) {
        e = &e->as<slang::ast::MemberAccessExpression>().value();
      } else {
        break;
      }
    }
    if (e->kind != slang::ast::ExpressionKind::NamedValue) {
      return;
    }
    const auto* sym = &e->as<slang::ast::NamedValueExpression>().symbol;
    if (sym->getType().getCanonicalType().isStruct()) {
      struct_writes.push_back({sym, &lhs, nonblocking});
    }
    if (seen.insert(sym).second) {
      order.emplace_back(sym);
    }
  }

  void handle(const slang::ast::AssignmentExpression& expr) {
    note(expr.left(), expr.isNonBlocking());
    visitDefault(expr);
  }
};
}  // namespace

void Slang_context::emit_full_case_else(const slang::ast::CaseStatement& stmt, const Lnast_nid& if_nid) {
  Fullcase_write_collector wc;
  for (const auto& group : stmt.items) {
    group.stmt->visit(wc);
  }

  auto else_stmts = builder_.add_if_stmts(if_nid);
  builder_.push_stmts(else_stmts);
  for (const auto* sym : wc.order) {
    if (sym->getType().getCanonicalType().isStruct()) {
      // Packed structs can be per-field bundles, with other fields driven by
      // another process. A scalar assignment to their root is both ill-typed
      // and wider than the case's write set. Use ordinary lvalue lowering for
      // precisely the written members, preserving each assignment's style.
      const auto saved_nonblocking = current_assign_nonblocking_;
      for (const auto& write : wc.struct_writes) {
        if (write.symbol != sym) {
          continue;
        }
        const auto ti = tinfo(*write.lhs->type);
        if (ti.bits > 0) {
          current_assign_nonblocking_ = write.nonblocking;
          assign_to(*write.lhs, absl::StrCat("0ub", std::string(static_cast<size_t>(ti.bits), '?')));
        }
      }
      current_assign_nonblocking_ = saved_nonblocking;
      continue;
    }
    if (is_memory_array(*sym) && !reg_syms_.contains(sym) && mem_info_.contains(sym)) {
      continue;  // element by element: no single value to give it, and any is allowed
    }
    // Width-matched unknown: `0ub????`. A bare `0ub?` would be one bit wide and
    // the assignment would narrow the variable.
    const bool to_state = writes_state(*sym) && !blocking_values_.contains(sym);
    const auto* part = to_state ? state_part(*sym) : nullptr;
    const auto bits = part != nullptr ? part->bits : to_state ? 0 : static_cast<int64_t>(tinfo(sym->getType()).bits);
    if (bits <= 0) {
      continue;  // non-integral (real/string/...): nothing sensible to don't-care
    }
    builder_.create_assign_stmts(write_target_of(*sym), absl::StrCat("0ub", std::string(static_cast<size_t>(bits), '?')));
    if (read_back_latches_.contains(sym)) {
      latches_due_.insert(sym);
    }
  }
  store_due_latches();
  builder_.pop_stmts();
}

bool Slang_context::unroll_tick(const slang::ast::Statement& stmt) {
  if (--unroll_budget_ > 0) {
    return true;
  }
  emit_error(stmt.sourceRange, "unroll-limit", "comptime", std::format("loop unroll limit of {} exhausted", options_.unroll_limit),
             "make the loop bounds compile-time constants, or raise --set compile.slang.unroll_limit");
  return false;
}

namespace {
// Does this statement subtree contain a `break` that binds to THIS loop? A
// nested loop's body is skipped: a break in there belongs to the inner loop.
bool subtree_has_break(const slang::ast::Statement& stmt) {
  bool found = false;
  auto v = slang::ast::makeVisitor(
      [&](auto& visitor, const slang::ast::BreakStatement&) {
        found = true;
        (void)visitor;
      },
      [&](auto&, const slang::ast::ForLoopStatement&) {},  // inner loop owns its breaks
      [&](auto&, const slang::ast::WhileLoopStatement&) {}, [&](auto&, const slang::ast::RepeatLoopStatement&) {},
      [&](auto&, const slang::ast::ForeachLoopStatement&) {});
  stmt.visit(v);
  return found;
}

bool subtree_has_return(const slang::ast::Statement& stmt) {
  bool found = false;
  auto v = slang::ast::makeVisitor([&](auto& visitor, const slang::ast::ReturnStatement&) {
    found = true;
    (void)visitor;
  });
  stmt.visit(v);
  return found;
}

const slang::ast::Expression* peel_loop_expr(const slang::ast::Expression& raw) {
  const auto* e = &raw;
  while (e->kind == slang::ast::ExpressionKind::Conversion) {
    e = &e->as<slang::ast::ConversionExpression>().operand();
  }
  return e;
}
}  // namespace

// A bare loop-control marker (`break` / `continue`), in the shape prp2lnast
// emits: the node plus one fresh tmp ref, no argument.
void Slang_context::emit_loop_marker(Lnast_ntype::Lnast_ntype_int head) {
  auto idx = builder_.add_child(head);
  auto& ln = *builder_.lnast;
  ln.add_child(idx, builder_.mint_tmp_ref());
}

// A `return` ends the inlined function, so the iterations after a taken one must not write anything: without
// the guard the LAST match of `for (...) if (v[i]) return i;` won.
bool Slang_context::returns_early(const slang::ast::Statement& body) const {
  return in_function_call_ && !func_returned_flag_.empty() && subtree_has_return(body);
}

int Slang_context::open_flag_guard(const std::string& flag) {
  auto guard = builder_.create_eq_stmts(flag, "0");
  auto if_id = builder_.create_if_stmt(false);
  builder_.add_if_cond(if_id, guard);
  builder_.push_stmts(builder_.add_if_stmts(if_id));
  return 1;
}

void Slang_context::lower_iteration(const slang::ast::Statement& body) {
  const int arms = returns_early(body) ? open_flag_guard(func_returned_flag_) : 0;
  lower_statement(body);
  if (arms != 0) {
    builder_.pop_stmts();
  }
}

void Slang_context::store_loop_counter(const Loop_counter& counter) {
  const auto* value = counter.kept != nullptr ? eval_ctx_->findLocal(counter.sym) : nullptr;
  if (value == nullptr || !value->isInteger()) {
    return;
  }
  const bool saved_nb = current_assign_nonblocking_;
  current_assign_nonblocking_ = false;  // a loop counter is a BLOCKING write
  assign_to(*counter.kept, const_text(value->integer()));
  store_due_latches();
  current_assign_nonblocking_ = saved_nb;
}

bool Slang_context::step_loop_counter(const slang::ast::Expression& target, const slang::ast::Expression& write) {
  if (target.kind != slang::ast::ExpressionKind::NamedValue) {
    return false;
  }
  const auto* sym = &target.as<slang::ast::NamedValueExpression>().symbol;
  const auto counter = std::ranges::find(loop_counters_, sym, &Loop_counter::sym);
  if (counter == loop_counters_.end()) {
    return false;
  }
  if (counter->depth != builder_.depth() || !try_eval(write)) {
    emit_unsupported(
        write.sourceRange, "loop-counter-write",
        absl::StrCat("the body of an unrolled loop writes its counter '", sym->name, "' under a condition, or with a value, that is only known at run time"),
        "leave the loop with `break`, or skip an iteration with `continue`");
    return true;
  }
  store_loop_counter(*counter);
  return true;
}

void Slang_context::declare_local(const slang::ast::VariableSymbol& sym) {
  const auto open = [&](const Lnast_nid& scope) {
    for (auto at = builder_.idx_stmts; !at.is_invalid(); at = builder_.lnast->get_parent(at)) {
      if (at == scope) {
        return true;
      }
    }
    return false;
  };
  if (const auto home = local_scopes_.find(&sym); home != local_scopes_.end() && !open(home->second)) {
    declared_.erase(&sym);
    if (is_tracked(sym)) {
      declared_.erase(&drive_symbol(sym));
    }
  }
  if (!declared_.contains(&sym)) {
    local_scopes_.insert_or_assign(&sym, builder_.idx_stmts);
  }
  declare_value_symbol(sym, /*force_reg=*/false);
}

bool Slang_context::lower_deferred_for(const slang::ast::ForLoopStatement& stmt) {
  using slang::ast::BinaryOperator;
  using slang::ast::ExpressionKind;
  using slang::ast::UnaryOperator;

  // A body containing `break` used to be refused here and sent to the unroller.
  // It no longer needs to be: the loop is emitted as an LNAST `for`, and uPass
  // owns break/continue (func_break/func_continue -> loop_exec/loop_next_active).
  if (stmt.loopVars.size() != 1 || stmt.stopExpr == nullptr || stmt.steps.size() != 1) {
    return false;
  }
  const auto* ivar = stmt.loopVars[0];
  const auto* init = ivar->getInitializer();
  if (init == nullptr) {
    return false;
  }

  const auto* stop = peel_loop_expr(*stmt.stopExpr);
  if (stop->kind != ExpressionKind::BinaryOp) {
    return false;
  }
  const auto& cmp = stop->as<slang::ast::BinaryExpression>();
  if (cmp.op != BinaryOperator::LessThan && cmp.op != BinaryOperator::LessThanEqual) {
    return false;
  }
  const auto* cmp_lhs = peel_loop_expr(cmp.left());
  if (cmp_lhs->kind != ExpressionKind::NamedValue || &cmp_lhs->as<slang::ast::NamedValueExpression>().symbol != ivar) {
    return false;
  }

  const auto* step = peel_loop_expr(*stmt.steps[0]);
  if (step->kind != ExpressionKind::UnaryOp) {
    return false;
  }
  const auto& inc = step->as<slang::ast::UnaryExpression>();
  if (inc.op != UnaryOperator::Preincrement && inc.op != UnaryOperator::Postincrement) {
    return false;
  }
  const auto* inc_arg = peel_loop_expr(inc.operand());
  if (inc_arg->kind != ExpressionKind::NamedValue || &inc_arg->as<slang::ast::NamedValueExpression>().symbol != ivar) {
    return false;
  }

  // The range is fixed before the first iteration.
  Counter_writes writes;
  auto names = slang::ast::makeVisitor([&](auto&, const slang::ast::ValueExpressionBase& value) { writes.syms.insert(&value.symbol); });
  stmt.stopExpr->visit(names);
  stmt.body.visit(writes);
  if (writes.alone != nullptr || writes.nested != nullptr) {
    return false;
  }

  auto start = to_int_value(lower_rvalue(*init));
  auto end = to_int_value(lower_rvalue(cmp.right()));
  if (cmp.op == BinaryOperator::LessThan) {
    end = builder_.create_minus_stmts(end, "1");  // LNAST ranges are inclusive
  }

  auto& ln = *builder_.lnast;
  auto range = builder_.add_child(Lnast_ntype::create_range());
  auto range_id = builder_.create_lnast_tmp();
  ln.add_child(range, Lnast_node::create_ref(range_id));
  builder_.add_value_child_pub(range, start);
  builder_.add_value_child_pub(range, end);

  // PYROPE HAS NO SHADOWING, and the `for` node BINDS its index. By the time we
  // get here the process has usually already emitted this symbol's lazy
  // `mut <name> = 0sb?` declare, so binding the loop to that same name nests the
  // `for`'s binding inside the declare's scope. Written as Pyrope that is a hard
  // error --
  //     variable shadowing: 'i' is already declared in an enclosing scope
  // -- but slang builds LNAST directly and never meets the parser check, so it
  // used to sail through and be mis-lowered instead: uPass moved the statements
  // that PRECEDED the loop after it, which silently dropped a pre-loop
  // initialization (`o = 8'd7; for (…) o = o + d[i];` lost the 7). Bind a FRESH
  // name the process cannot have declared, and point every body read of the
  // symbol at it for as long as we are inside the body.
  auto loop_name = fresh_local("idx");
  const auto prev_it = sym_lname_.find(ivar);
  const bool had_prev = prev_it != sym_lname_.end();
  std::string prev_name = had_prev ? prev_it->second : std::string{};
  sym_lname_[ivar] = loop_name;

  auto loop = builder_.add_child(Lnast_ntype::create_for());
  ln.add_child(loop, Lnast_node::create_ref(loop_name));
  ln.add_child(loop, Lnast_node::create_ref(range_id));
  auto body = ln.add_child(loop, Lnast_ntype::create_stmts());

  const bool was_declared = declared_.contains(ivar);
  declared_.insert(ivar);  // the for node, rather than a declare, binds it
  builder_.push_stmts(body);
  loop_rolled_.push_back(true);  // break/continue in here become LNAST markers
  lower_iteration(stmt.body);
  loop_rolled_.pop_back();
  builder_.pop_stmts();
  if (!was_declared) {
    declared_.erase(ivar);
  }
  if (had_prev) {
    sym_lname_[ivar] = prev_name;
  } else {
    sym_lname_.erase(ivar);
  }
  ln.add_child(loop, Lnast_node::create_const("val"));
  return true;
}

void Slang_context::lower_for_loop(const slang::ast::ForLoopStatement& stmt) {
  if (!eval_ctx_) {
    emit_unsupported(stmt.sourceRange, "unsupported-loop", "for loop outside an evaluable context");
    return;
  }

  // `--set compile.slang.roll_loops=true`: hand a canonical loop to LNAST intact
  // rather than unrolling it here. A non-canonical shape falls through to the
  // unroller below.
  if (options_.roll_loops && lower_deferred_for(stmt)) {
    return;
  }

  // Bind the loop variables as EvalContext locals so the stop/step
  // expressions and body reads of them constant-fold (tier 1).
  std::vector<const slang::ast::ValueSymbol*> locals;
  // A counter declared OUTSIDE the for-header OUTLIVES the loop: SystemVerilog
  // leaves it at the value that failed the stop test (or, with a `break`, at
  // the breaking iteration's value), and real code READS it afterwards --
  // cva6's miss_handler indexes the AMO bypass port with it
  // (`bypass_ports_req[id] = amo_bypass_req` after `for (id = 0; id < NR_PORTS;
  // id++)`), and pmp's `if (i == NrPMPEntries)` no-match fallback tests it. The
  // unroll steps the counter COMPTIME only, so without an explicit write-back
  // every such read binds to the declare-time `0sb?` poison and the whole cone
  // folds to x -- silently, with a clean exit 0.
  //
  // Keep the assignment TARGET EXPRESSION, not just the symbol, so the
  // write-back rides the normal lvalue path (lazy declare + note_write +
  // struct/bundle-port split). A counter declared IN the header
  // (`for (int i = 0; ...)`) goes out of scope with the loop in SV too, so it
  // is deliberately NOT recorded here.
  std::vector<std::pair<const slang::ast::ValueSymbol*, const slang::ast::Expression*>> outlives;
  for (const auto* lv : stmt.loopVars) {
    slang::ConstantValue init;
    if (const auto* ie = lv->getInitializer()) {
      if (auto cv = try_eval(*ie)) {
        init = *cv;
      }
    }
    if (init.bad()) {
      emit_error(stmt.sourceRange, "non-const-loop-init", "comptime", "for-loop initializer must be compile-time constant");
      return;
    }
    eval_ctx_->createLocal(lv, init);
    locals.push_back(lv);
  }
  if (stmt.loopVars.empty()) {
    // `for (i = 0; ...)` over a variable declared OUTSIDE the for-header (e.g.
    // a module-scope `integer i`, as the firtool-generated SRAM models use).
    // slang doesn't list it in loopVars, and try_eval of `i = 0` fails until
    // `i` is an EvalContext local — so bind the assigned variable here, seeded
    // with the init value. The loop is unrolled, so the counter is comptime.
    for (const auto* ie : stmt.initializers) {
      if (ie->kind == slang::ast::ExpressionKind::Assignment) {
        const auto& assign = ie->as<slang::ast::AssignmentExpression>();
        if (assign.left().kind == slang::ast::ExpressionKind::NamedValue) {
          const auto& sym = assign.left().as<slang::ast::NamedValueExpression>().symbol;
          if (auto cv = try_eval(assign.right())) {
            eval_ctx_->createLocal(&sym, *cv);
            locals.push_back(&sym);
            outlives.emplace_back(&sym, &assign.left());
            continue;
          }
        }
      }
      if (!try_eval(*ie)) {  // eval applies the assignment to a local
        emit_error(stmt.sourceRange, "non-const-loop-init", "comptime", "for-loop initializer must be compile-time constant");
        return;
      }
    }
  }

  // slang sometimes cannot evaluate a bound that is semantically constant
  // only after function/config bindings reach uPass (CVA6's Cfg.Nr*Rules).
  // Preserve the canonical loop instead of rejecting it at this frontend.
  if (stmt.stopExpr != nullptr && !try_eval(*stmt.stopExpr)) {
    for (const auto* lv : locals) {
      eval_ctx_->deleteLocal(lv);
    }
    if (lower_deferred_for(stmt)) {
      return;
    }
    emit_error(stmt.stopExpr->sourceRange, "non-const-loop-bound", "comptime", "for-loop condition must be compile-time constant to unroll",
               "only canonical increasing loops can defer their bound to uPass");
    return;
  }

  // A `break` in the body (the priority-select idiom: `if (req[i]) break;`)
  // needs a runtime flag, since which iteration wins is not comptime. Only set
  // one up when the body actually has a break, so every other loop keeps its
  // previous emission byte for byte.
  std::string brk_flag;
  if (subtree_has_break(stmt.body)) {
    brk_flag = fresh_local("brk");
    builder_.create_declare_stmts(brk_flag, "mut", "", "");
    builder_.create_assign_stmts(brk_flag, "0");
  }
  // Push UNCONDITIONALLY (the empty sentinel when this loop owns no flag) so a
  // `break` that reaches this frame can never raise an OUTER loop's flag.
  break_flags_.push_back(brk_flag);

  // `<counter> = <its comptime value right now>`, emitted into whatever stmts
  // block is on top. Must run while the EvalContext local is still alive.
  const auto emit_counter_writeback = [&] {
    for (const auto& [sym, lhs] : outlives) {
      set_pending_loc(stmt.sourceRange);
      store_loop_counter({sym, lhs, 0});
      clear_pending_loc();
    }
  };
  Counter_writes writes;
  writes.syms.insert(locals.begin(), locals.end());
  stmt.body.visit(writes);
  if (writes.nested != nullptr) {
    emit_unsupported(writes.nested->sourceRange, "loop-counter-write", "the body of an unrolled loop can only write the counter in a statement of its own");
  }
  const auto outer_counters = loop_counters_.size();
  if (writes.alone != nullptr) {
    for (const auto* sym : locals) {
      const auto kept = std::ranges::find(outlives, sym, [](const auto& entry) { return entry.first; });
      loop_counters_.push_back({sym, kept == outlives.end() ? nullptr : kept->second, 0});
    }
  }

  const bool returns = returns_early(stmt.body);
  const auto open_exit_guards = [&] {
    int arms = brk_flag.empty() ? 0 : open_flag_guard(brk_flag);
    arms += returns ? open_flag_guard(func_returned_flag_) : 0;
    return arms;
  };
  const auto close_guards = [&](int arms) {
    while (arms-- > 0) {
      builder_.pop_stmts();
    }
  };

  // An unroll that ABORTED (budget exhausted, non-const stop/step) leaves the
  // counter at a partial value; writing that back would ship a wrong constant
  // on top of an already-reported error.
  bool unroll_ok = true;

  loop_rolled_.push_back(false);  // this body is UNROLLED: break uses brk_flag
  while (true) {
    if (stmt.stopExpr != nullptr) {
      auto cv = try_eval(*stmt.stopExpr);
      if (!cv) {
        emit_error(stmt.stopExpr->sourceRange, "non-const-loop-bound", "comptime", "for-loop condition must be compile-time constant to unroll",
                   "only constant-bounded loops are synthesizable by --reader slang");
        unroll_ok = false;
        break;
      }
      if (!cv->isTrue()) {
        break;
      }
    }
    if (!unroll_tick(stmt)) {
      unroll_ok = false;  // budget exhausted; unroll_tick already reported it
      break;
    }

    // `if (not broken and not returned) { <body> }` — an iteration after the
    // break or the return is taken must not write anything. Assignments are
    // last-wins in program order, so without the guard every later iteration
    // would overwrite the winner.
    const int arms = open_exit_guards();
    if (arms != 0) {
      // The counter holds THIS iteration's value for the whole iteration, and a
      // taken exit freezes it there. So the write goes at the TOP of the
      // guarded arm: last-wins plus the guard make the SURVIVING write the
      // exiting iteration's. (Without an exit the terminal write below is the
      // last one anyway, so no per-iteration store is emitted in that case.)
      emit_counter_writeback();
    }
    for (auto i = outer_counters; i < loop_counters_.size(); ++i) {
      loop_counters_[i].depth = builder_.depth();
    }
    lower_statement(stmt.body);
    close_guards(arms);

    bool stepped = true;
    for (const auto* se : stmt.steps) {
      if (!try_eval(*se)) {
        emit_error(se->sourceRange, "non-const-loop-step", "comptime", "for-loop step must be compile-time evaluable");
        stepped = false;
        break;
      }
    }
    if (!stepped) {
      unroll_ok = false;
      break;
    }
    if (stmt.stopExpr == nullptr && stmt.steps.empty()) {
      emit_error(stmt.sourceRange, "loop-no-progress", "comptime", "for loop without condition or step cannot unroll");
      unroll_ok = false;
      break;
    }
  }

  // Loop exit: the counter holds the first value that FAILED the stop test.
  // With a runtime break or return it only reaches that value when none fired,
  // so the terminal write is guarded the same way the iterations are.
  if (unroll_ok && !outlives.empty()) {
    const int arms = open_exit_guards();
    emit_counter_writeback();
    close_guards(arms);
  }

  loop_rolled_.pop_back();
  break_flags_.pop_back();
  loop_counters_.resize(outer_counters);

  for (const auto* lv : locals) {
    eval_ctx_->deleteLocal(lv);
  }
}

// Recognize a counted scan with a runtime early-stop predicate. The adjacent
// initializer and the unconditional, unique counter update prove a finite bound;
// arbitrary runtime while loops still diagnose rather than silently truncating.
bool Slang_context::lower_bounded_while(const slang::ast::WhileLoopStatement& stmt, const slang::ast::Statement& initializer) {
  using slang::ast::BinaryOperator;
  using slang::ast::ExpressionKind;
  using slang::ast::UnaryOperator;
  const slang::ast::ValueSymbol* counter = nullptr;
  const slang::ast::Expression* initial = nullptr;
  if (initializer.kind == StatementKind::ExpressionStatement) {
    const auto& expr = initializer.as<slang::ast::ExpressionStatement>().expr;
    if (expr.kind != ExpressionKind::Assignment) {
      return false;
    }
    const auto& a = expr.as<slang::ast::AssignmentExpression>();
    if (a.isNonBlocking() || a.isCompound() || a.left().kind != ExpressionKind::NamedValue) {
      return false;
    }
    counter = &a.left().as<slang::ast::NamedValueExpression>().symbol;
    initial = &a.right();
  } else if (initializer.kind == StatementKind::VariableDeclaration) {
    counter = &initializer.as<slang::ast::VariableDeclStatement>().symbol;
    initial = counter->getInitializer();
  }
  if (!counter || !initial) {
    return false;
  }
  auto first = try_eval_int(*initial);
  if (!first || *first < 0) {
    return false;
  }
  auto preserving_expr = [&](const slang::ast::Expression& e) {
    const auto* p = &e;
    while (p->kind == ExpressionKind::Conversion) {
      if (!p->type->isIntegral() || p->type->getBitWidth() < counter->getType().getBitWidth()) {
        return p;
      }
      p = &p->as<slang::ast::ConversionExpression>().operand();
    }
    return p;
  };
  auto is_counter = [&](const slang::ast::Expression& e) {
    const auto* p = preserving_expr(e);
    return p->kind == ExpressionKind::NamedValue && &p->as<slang::ast::NamedValueExpression>().symbol == counter;
  };

  // Only conjunctions imply that every executed iteration satisfies the bound.
  // Bitwise AND qualifies when both operands are single-bit predicates (Wally).
  std::optional<int64_t> bound;
  std::function<void(const slang::ast::Expression&)> find_bound = [&](const auto& raw) {
    const auto* e = peel_loop_expr(raw);
    if (e->kind != ExpressionKind::BinaryOp) {
      return;
    }
    const auto& b = e->template as<slang::ast::BinaryExpression>();
    if (b.op == BinaryOperator::LogicalAnd || (b.op == BinaryOperator::BinaryAnd && b.left().type->getBitWidth() == 1 && b.right().type->getBitWidth() == 1)) {
      find_bound(b.left());
      find_bound(b.right());
    } else if (b.op == BinaryOperator::LessThan && is_counter(b.left())) {
      if (auto limit = try_eval_int(b.right()); limit && *limit >= 0) {
        bound = bound ? std::min(*bound, *limit) : *limit;
      }
    }
  };
  find_bound(stmt.cond);
  if (!bound) {
    return false;
  }

  const auto* tail = &stmt.body;
  while (true) {
    if (tail->kind == StatementKind::Block) {
      tail = &tail->as<slang::ast::BlockStatement>().body;
    } else if (tail->kind == StatementKind::List && !tail->as<slang::ast::StatementList>().list.empty()) {
      tail = tail->as<slang::ast::StatementList>().list.back();
    } else {
      break;
    }
  }
  if (tail->kind != StatementKind::ExpressionStatement) {
    return false;
  }
  const auto& step = tail->as<slang::ast::ExpressionStatement>().expr;
  bool unit_step = false;
  if (step.kind == ExpressionKind::Assignment) {
    const auto& a = step.as<slang::ast::AssignmentExpression>();
    const auto* rhs = preserving_expr(a.right());
    if (!a.isNonBlocking() && !a.isCompound() && is_counter(a.left()) && rhs->kind == ExpressionKind::BinaryOp) {
      const auto& sum = rhs->as<slang::ast::BinaryExpression>();
      unit_step = sum.op == BinaryOperator::Add && is_counter(sum.left()) && try_eval_int(sum.right()) == 1;
    }
  } else if (step.kind == ExpressionKind::UnaryOp) {
    const auto& u = step.as<slang::ast::UnaryExpression>();
    unit_step = (u.op == UnaryOperator::Preincrement || u.op == UnaryOperator::Postincrement) && is_counter(u.operand());
  }
  if (!unit_step) {
    return false;
  }

  int writes = 0;
  bool unsafe = false;
  auto scan = slang::ast::makeVisitor(
      [&](auto& visitor, const slang::ast::AssignmentExpression& a) {
        if (is_counter(a.left())) {
          ++writes;
        } else {
          Fullcase_write_collector wc;
          wc.note(a.left());
          if (wc.seen.contains(counter)) {
            unsafe = true;
          }
        }
        visitor.visitDefault(a);
      },
      [&](auto& visitor, const slang::ast::UnaryExpression& u) {
        if (u.op == UnaryOperator::Preincrement || u.op == UnaryOperator::Postincrement || u.op == UnaryOperator::Predecrement
            || u.op == UnaryOperator::Postdecrement) {
          if (is_counter(u.operand())) {
            ++writes;
          } else {
            unsafe = true;
          }
        }
        visitor.visitDefault(u);
      },
      [&](auto&, const slang::ast::CallExpression&) { unsafe = true; }, [&](auto&, const slang::ast::BreakStatement&) { unsafe = true; },
      [&](auto&, const slang::ast::ContinueStatement&) { unsafe = true; }, [&](auto&, const slang::ast::ReturnStatement&) { unsafe = true; });
  stmt.cond.visit(scan);
  if (writes != 0 || unsafe) {
    return false;
  }
  stmt.body.visit(scan);
  if (writes != 1 || unsafe) {
    return false;
  }
  const auto ti = tinfo(counter->getType());
  const int magnitude = ti.bits - (ti.is_signed ? 1 : 0);
  if (magnitude <= 0 || (magnitude < 63 && *bound >= (int64_t{1} << magnitude))) {
    return false;
  }

  const int64_t trips = std::max(int64_t{0}, *bound - *first);
  if (trips >= unroll_budget_) {
    emit_error(stmt.sourceRange, "unroll-limit", "comptime", "bounded while loop exceeds the remaining unroll budget");
    return true;
  }
  Unflagged_loop_scope loop_scope(this);
  // Nest each successor in the preceding iteration's taken arm. A false
  // condition exits the entire scan, and the intermediate counter values stay
  // constant within those arms (avoiding a dynamic selector / phi per trip).
  int64_t arms = 0;
  for (int64_t k = 0; k < trips; ++k) {
    if (!unroll_tick(stmt)) {
      break;
    }
    auto condition = booleanize(lower_rvalue(stmt.cond));
    auto arm = builder_.create_if_stmt(false);
    builder_.add_if_cond(arm, condition);
    builder_.push_stmts(builder_.add_if_stmts(arm));
    ++arms;
    lower_statement(stmt.body);
  }
  while (arms-- > 0) {
    builder_.pop_stmts();
  }
  return true;
}

void Slang_context::lower_while_loop(const slang::ast::Statement& stmt) {
  const slang::ast::Expression* cond = nullptr;
  const slang::ast::Statement* body = nullptr;
  bool at_least = false;
  int64_t count = -1;

  if (stmt.kind == StatementKind::WhileLoop) {
    const auto& w = stmt.as<slang::ast::WhileLoopStatement>();
    cond = &w.cond;
    body = &w.body;
  } else if (stmt.kind == StatementKind::DoWhileLoop) {
    const auto& w = stmt.as<slang::ast::DoWhileLoopStatement>();
    cond = &w.cond;
    body = &w.body;
    at_least = true;
  } else {
    const auto& r = stmt.as<slang::ast::RepeatLoopStatement>();
    auto c = try_eval_int(r.count);
    if (!c) {
      emit_error(stmt.sourceRange, "non-const-repeat", "comptime", "repeat count must be compile-time constant");
      return;
    }
    count = *c;
    body = &r.body;
  }

  // while/do-while/repeat unroll here WITHOUT a `broken` flag, so a `break` in
  // the body has nothing of its own to raise. Mark the stacks accordingly: the
  // Break arm then refuses instead of raising an OUTER for-loop's flag (which
  // would terminate the wrong loop), and it never mistakes an outer ROLLED
  // loop's marker semantics for its own.
  Unflagged_loop_scope loop_scope(this);

  if (count >= 0) {
    for (int64_t i = 0; i < count; ++i) {
      if (!unroll_tick(stmt)) {
        return;
      }
      lower_iteration(*body);
    }
    return;
  }

  // while/do-while: unrollable only when the condition stays compile-time
  // (it must depend on locals the body steps via blocking const writes).
  bool first = true;
  while (true) {
    if (!first || !at_least) {
      auto cv = try_eval(*cond);
      if (!cv) {
        emit_unsupported(cond->sourceRange, "non-const-while", "while loops with non-constant conditions are not supported by --reader slang");
        return;
      }
      if (!cv->isTrue()) {
        return;
      }
    }
    first = false;
    if (!unroll_tick(stmt)) {
      return;
    }
    lower_iteration(*body);
  }
}

void Slang_context::lower_foreach(const slang::ast::ForeachLoopStatement& stmt) {
  if (!eval_ctx_) {
    emit_unsupported(stmt.sourceRange, "unsupported-loop", "foreach outside an evaluable context");
    return;
  }

  // Recursive per-dimension unroll with the loop vars bound as eval locals.
  std::vector<const slang::ast::ForeachLoopStatement::LoopDim*> dims;
  for (const auto& d : stmt.loopDims) {
    dims.push_back(&d);
  }

  std::function<void(size_t)> recurse = [&](size_t level) {
    if (level == dims.size()) {
      lower_iteration(stmt.body);
      return;
    }
    const auto& dim = *dims[level];
    if (!dim.range) {
      emit_unsupported(stmt.sourceRange, "dynamic-foreach", "foreach over a dynamically sized dimension");
      return;
    }
    if (dim.loopVar == nullptr) {  // skipped dimension `[, j]`
      recurse(level + 1);
      return;
    }
    eval_ctx_->createLocal(dim.loopVar);
    // from the left bound to the right one: 7 down to 0 for `[7:0]`
    const int32_t step = dim.range->isDescending() ? -1 : 1;
    for (int32_t i = dim.range->left; dim.range->containsPoint(i); i += step) {
      if (!unroll_tick(stmt)) {
        break;
      }
      *eval_ctx_->findLocal(dim.loopVar) = slang::SVInt(32, static_cast<uint64_t>(i), true);
      recurse(level + 1);
    }
    eval_ctx_->deleteLocal(dim.loopVar);
  };
  // Same as lower_while_loop: unrolled here, owns no `broken` flag (see
  // Unflagged_loop_scope).
  Unflagged_loop_scope loop_scope(this);
  recurse(0);
}
