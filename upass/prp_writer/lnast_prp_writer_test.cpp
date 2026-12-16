// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "lnast_prp_writer.hpp"

#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

#include "gtest/gtest.h"
#include "lnast.hpp"
#include "lnast_manager.hpp"
#include "prp2lnast.hpp"
#include "upass_runner.hpp"

namespace {

// ── Helpers ──────────────────────────────────────────────────────────────────

// Run upass with the given pass names on `ln`, take the staging LNAST,
// and return the Pyrope 3.0 text produced by Lnast_prp_writer.
static std::string run_and_emit(std::shared_ptr<Lnast> ln, const std::vector<std::string>& passes = {}) {
  auto lm = std::make_shared<upass::Lnast_manager>(ln);
  uPass_runner runner(lm, passes);
  runner.run();
  auto staging = runner.take_staging();
  if (!staging) {
    return "";
  }

  std::ostringstream oss;
  Lnast_prp_writer writer(oss, staging);
  writer.write_all();
  return oss.str();
}

// Build:  top → stmts → assign(lhs, rhs_const)
static std::shared_ptr<Lnast> make_assign_lnast(std::string_view lhs, std::string_view rhs_val, std::string_view top_name = "test") {
  auto ln = std::make_shared<Lnast>(std::string(top_name));
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());
  auto asgn = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(asgn, Lnast_node::create_ref(lhs));
  ln->add_child(asgn, Lnast_node::create_const(rhs_val));
  return ln;
}

}  // namespace

// ── Test 1: plain assign survives and is emitted as `mut x = 3` ─────────────
TEST(LnastPrpWriter, AssignEmittedAsMut) {
  auto ln = make_assign_lnast("out", "3", "assign_test");
  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("out"), std::string::npos) << output;
  EXPECT_NE(output.find("3"), std::string::npos) << output;
}

// ── Test 2: add_trivial pattern — constprop DCEs all-tmp intermediates ───────
// LNAST:  assign x=1, assign y=2, %c = x+y, eq %1 = %c==3, cassert %1
// After constprop: all three-underscore temps (%c, %1) are eliminated
// because they are provably constant and only used in further constant folds.
// The comb block header must appear; no % temp tokens should remain.
TEST(LnastPrpWriter, TmpsAreDCEdByConstprop) {
  auto ln = std::make_shared<Lnast>("add_trivial");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  // x = 1
  auto ax = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(ax, Lnast_node::create_ref("x"));
  ln->add_child(ax, Lnast_node::create_const("1"));

  // y = 2
  auto ay = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(ay, Lnast_node::create_ref("y"));
  ln->add_child(ay, Lnast_node::create_const("2"));

  // %c = x + y
  auto plus = ln->add_child(stmts, Lnast_ntype::create_plus());
  ln->add_child(plus, Lnast_node::create_ref("%c"));
  ln->add_child(plus, Lnast_node::create_ref("x"));
  ln->add_child(plus, Lnast_node::create_ref("y"));

  // cassert %c == 3  →  eq node: %1 = %c == 3
  auto eq = ln->add_child(stmts, Lnast_ntype::create_eq());
  ln->add_child(eq, Lnast_node::create_ref("%1"));
  ln->add_child(eq, Lnast_node::create_ref("%c"));
  ln->add_child(eq, Lnast_node::create_const("3"));

  auto ca = ln->add_child(stmts, Lnast_ntype::create_cassert());
  ln->add_child(ca, Lnast_node::create_ref("%1"));

  auto output = run_and_emit(ln, {"constprop"});

  // Bare LNASTs (no func_def) have no comb wrapper — write_top() just emits
  // the statements directly.  The key invariant is that tmp tokens are DCE'd.
  EXPECT_EQ(output.find('%'), std::string::npos) << "Tmps should be DCE'd: " << output;
}

// ── Test 3: plus node emits infix a + b ──────────────────────────────────────
TEST(LnastPrpWriter, PlusEmittedAsInfix) {
  auto ln = std::make_shared<Lnast>("infix_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  // out = a + b
  auto plus = ln->add_child(stmts, Lnast_ntype::create_plus());
  ln->add_child(plus, Lnast_node::create_ref("out"));
  ln->add_child(plus, Lnast_node::create_ref("a"));
  ln->add_child(plus, Lnast_node::create_ref("b"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("out"), std::string::npos) << output;
  EXPECT_NE(output.find('+'), std::string::npos) << output;
  EXPECT_NE(output.find('a'), std::string::npos) << output;
  EXPECT_NE(output.find('b'), std::string::npos) << output;
  // Must NOT use call form
  EXPECT_EQ(output.find("add("), std::string::npos) << "Should be infix: " << output;
}

// ── Test 4: eq node emits == ──────────────────────────────────────────────────
TEST(LnastPrpWriter, EqEmittedAsDoubleEquals) {
  auto ln = std::make_shared<Lnast>("eq_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  // out = a == b
  auto eq = ln->add_child(stmts, Lnast_ntype::create_eq());
  ln->add_child(eq, Lnast_node::create_ref("out"));
  ln->add_child(eq, Lnast_node::create_ref("a"));
  ln->add_child(eq, Lnast_node::create_ref("b"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("=="), std::string::npos) << output;
  EXPECT_EQ(output.find("eq("), std::string::npos) << "Should be infix: " << output;
}

// ── Test 5: cassert emits with parentheses (new grammar) ─────────────────────
// All four verification statements share ONE LNAST node; the obligation kind
// rides in a sentinel const child ahead of the optional message, and NO
// sentinel means a plain `assert` (that is what prp2lnast emits). The writer
// must round-trip the ORIGINAL keyword: emitting everything as `cassert`
// silently retyped an `assert` into an elaboration check.
TEST(LnastPrpWriter, CassertHasParens) {
  auto ln = std::make_shared<Lnast>("cassert_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto ca = ln->add_child(stmts, Lnast_ntype::create_cassert());
  ln->add_child(ca, Lnast_node::create_ref("cond"));
  ln->add_child(ca, Lnast_node::create_const("__fkind__cassert"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("cassert(cond)"), std::string::npos) << output;
  EXPECT_EQ(output.find("__fkind__"), std::string::npos) << "sentinel leaked into the emitted Pyrope: " << output;
}

TEST(LnastPrpWriter, VerificationKindRoundTrips) {
  struct Case {
    const char* sentinel;  // nullptr = no sentinel (a plain assert)
    const char* expect;
  };
  const Case cases[] = {
      {                 nullptr,        "assert(cond)"},
      {       "__fkind__assume",        "assume(cond)"},
      {"__fkind__assert_always", "assert_always(cond)"},
      {      "__fkind__cassert",       "cassert(cond)"},
  };
  for (const auto& c : cases) {
    auto ln = std::make_shared<Lnast>("kind_test");
    ln->set_root(Lnast_ntype::create_top());
    auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());
    auto ca = ln->add_child(stmts, Lnast_ntype::create_cassert());
    ln->add_child(ca, Lnast_node::create_ref("cond"));
    if (c.sentinel != nullptr) {
      ln->add_child(ca, Lnast_node::create_const(c.sentinel));
    }
    auto output = run_and_emit(ln, {"noop"});
    EXPECT_NE(output.find(c.expect), std::string::npos) << "wanted " << c.expect << " in: " << output;
    EXPECT_EQ(output.find("__fkind__"), std::string::npos) << "sentinel leaked: " << output;
  }
}

// A user MESSAGE is never a kind sentinel, even when it contains (or equals)
// the sentinel text: an unanchored match here let `assert(x, "…__fkind__assume…")`
// retype itself into an assume the solver then USED as a hypothesis, reporting
// a false property as PROVEN at exit 0.
TEST(LnastPrpWriter, MessageCannotSpoofKind) {
  auto ln = std::make_shared<Lnast>("spoof_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());
  auto ca = ln->add_child(stmts, Lnast_ntype::create_cassert());
  ln->add_child(ca, Lnast_node::create_ref("cond"));
  ln->add_child(ca, Lnast_node::create_const("'see __fkind__assume in the manual'"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("assert(cond"), std::string::npos) << output;
  EXPECT_EQ(output.find("assume(cond"), std::string::npos) << "message spoofed the kind: " << output;
}

// ── Test 6: if with const-true condition is pruned ───────────────────────────
TEST(LnastPrpWriter, TrueIfPrunedInOutput) {
  auto ln = std::make_shared<Lnast>("if_prune_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  // if true { out = src }     `src` is undeclared so constprop can't fold the
  // assign to a known constant and DCE it — that lets us observe the splice.
  auto if_nid = ln->add_child(stmts, Lnast_ntype::create_if());
  ln->add_child(if_nid, Lnast_node::create_const("true"));
  auto then_s = ln->add_child(if_nid, Lnast_ntype::create_stmts());
  auto asgn = ln->add_child(then_s, Lnast_ntype::create_store());
  ln->add_child(asgn, Lnast_node::create_ref("out"));
  ln->add_child(asgn, Lnast_node::create_ref("src"));

  auto output = run_and_emit(ln, {"constprop"});
  // Slice 7 pruned the if — no `if` keyword in output.
  EXPECT_EQ(output.find("if "), std::string::npos) << "if should be pruned: " << output;
  // The then-branch assignment was spliced in.
  EXPECT_NE(output.find("out"), std::string::npos) << output;
  EXPECT_NE(output.find("src"), std::string::npos) << output;
}

// ── Test 7: bare ref names pass through ──────────────────────────────────────
TEST(LnastPrpWriter, BarePortNamesPassThrough) {
  auto ln = std::make_shared<Lnast>("bare_name_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto asgn = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(asgn, Lnast_node::create_ref("out"));
  ln->add_child(asgn, Lnast_node::create_ref("in"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("out"), std::string::npos) << output;
  EXPECT_NE(output.find("in"), std::string::npos) << output;
}

// The re-pinned parser reserves the type word `Clear` and
// the keyword `try`, so a name spelled so (from Verilog, say) must be written
// back backticked. The lowercase `clear` stays an ordinary, bare name.
TEST(LnastPrpWriter, ClearAndTryNamesAreBackticked) {
  auto ln = std::make_shared<Lnast>("clear_try_name_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto a1 = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(a1, Lnast_node::create_ref("Clear"));
  ln->add_child(a1, Lnast_node::create_ref("try"));
  auto a2 = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(a2, Lnast_node::create_ref("clear"));
  ln->add_child(a2, Lnast_node::create_ref("Clear"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("`Clear`"), std::string::npos) << output;
  EXPECT_NE(output.find("`try`"), std::string::npos) << output;
  EXPECT_EQ(output.find("`clear`"), std::string::npos) << output;
}

// `clock` and `reset` are ordinary names since the upper-case type rule (only the
// types `Clock`/`Reset` are reserved): a translated Verilog port or wire with
// either spelling is written bare, never with the old-style backticks.
TEST(LnastPrpWriter, ClockAndResetNamesAreBare) {
  auto ln = std::make_shared<Lnast>("clock_reset_name_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto a1 = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(a1, Lnast_node::create_ref("reset"));
  ln->add_child(a1, Lnast_node::create_ref("clock"));
  auto a2 = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(a2, Lnast_node::create_ref("Reset"));
  ln->add_child(a2, Lnast_node::create_ref("Clock"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_EQ(output.find("`reset`"), std::string::npos) << output;
  EXPECT_EQ(output.find("`clock`"), std::string::npos) << output;
  EXPECT_NE(output.find("reset"), std::string::npos) << output;
  // The type words stay reserved, so they are still backticked.
  EXPECT_NE(output.find("`Reset`"), std::string::npos) << output;
  EXPECT_NE(output.find("`Clock`"), std::string::npos) << output;
}

// ── Test 8: if/else with unknown condition — structure preserved ──────────────
// if cond { out = then_v } else { out = else_v }
// `cond`/`then_v`/`else_v` are undeclared — constprop can't fold the cond
// or the assigns → full if/else emitted.
TEST(LnastPrpWriter, UnknownCondIfElsePreserved) {
  auto ln = std::make_shared<Lnast>("if_else_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto if_nid = ln->add_child(stmts, Lnast_ntype::create_if());
  ln->add_child(if_nid, Lnast_node::create_ref("cond"));

  auto then_s = ln->add_child(if_nid, Lnast_ntype::create_stmts());
  auto asgn1 = ln->add_child(then_s, Lnast_ntype::create_store());
  ln->add_child(asgn1, Lnast_node::create_ref("out"));
  ln->add_child(asgn1, Lnast_node::create_ref("then_v"));

  auto else_s = ln->add_child(if_nid, Lnast_ntype::create_stmts());
  auto asgn2 = ln->add_child(else_s, Lnast_ntype::create_store());
  ln->add_child(asgn2, Lnast_node::create_ref("out"));
  ln->add_child(asgn2, Lnast_node::create_ref("else_v"));

  auto output = run_and_emit(ln, {"constprop"});
  EXPECT_NE(output.find("if "), std::string::npos) << "if must be kept: " << output;
  EXPECT_NE(output.find("else"), std::string::npos) << "else must appear: " << output;
  EXPECT_NE(output.find("cond"), std::string::npos) << "condition missing: " << output;
  EXPECT_NE(output.find("then_v"), std::string::npos) << "then-val missing: " << output;
  EXPECT_NE(output.find("else_v"), std::string::npos) << "else-val missing: " << output;
}

// ── Test 9: multiple statements emitted in order ──────────────────────────────
// Two port assigns back-to-back — both must appear in the right order.
TEST(LnastPrpWriter, MultipleStatementsInOrder) {
  auto ln = std::make_shared<Lnast>("multi_stmt");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto a1 = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(a1, Lnast_node::create_ref("x"));
  ln->add_child(a1, Lnast_node::create_const("1"));

  auto a2 = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(a2, Lnast_node::create_ref("y"));
  ln->add_child(a2, Lnast_node::create_const("2"));

  auto output = run_and_emit(ln, {"noop"});
  auto px = output.find("x");
  auto py = output.find("y");
  EXPECT_NE(px, std::string::npos) << output;
  EXPECT_NE(py, std::string::npos) << output;
  // x must appear before y (emission order preserved)
  EXPECT_LT(px, py) << "x must come before y: " << output;
}

// ── Test 10: arithmetic operators emit correct infix symbols ─────────────────
TEST(LnastPrpWriter, ArithmeticOperatorsInfix) {
  auto ln = std::make_shared<Lnast>("arith_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  // r1 = a - b
  auto minus = ln->add_child(stmts, Lnast_ntype::create_minus());
  ln->add_child(minus, Lnast_node::create_ref("r1"));
  ln->add_child(minus, Lnast_node::create_ref("a"));
  ln->add_child(minus, Lnast_node::create_ref("b"));

  // r2 = a * b
  auto mult = ln->add_child(stmts, Lnast_ntype::create_mult());
  ln->add_child(mult, Lnast_node::create_ref("r2"));
  ln->add_child(mult, Lnast_node::create_ref("a"));
  ln->add_child(mult, Lnast_node::create_ref("b"));

  // r3 = a / b
  auto divn = ln->add_child(stmts, Lnast_ntype::create_div());
  ln->add_child(divn, Lnast_node::create_ref("r3"));
  ln->add_child(divn, Lnast_node::create_ref("a"));
  ln->add_child(divn, Lnast_node::create_ref("b"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find('-'), std::string::npos) << "minus missing: " << output;
  EXPECT_NE(output.find('*'), std::string::npos) << "mult missing: " << output;
  EXPECT_NE(output.find('/'), std::string::npos) << "div missing: " << output;
  // Must not use call form
  EXPECT_EQ(output.find("sub("), std::string::npos) << output;
  EXPECT_EQ(output.find("mul("), std::string::npos) << output;
  EXPECT_EQ(output.find("div("), std::string::npos) << output;
}

// ── Test 11: bitwise and logical operators ────────────────────────────────────
TEST(LnastPrpWriter, BitwiseAndLogicalOperators) {
  auto ln = std::make_shared<Lnast>("bitlog_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  // r1 = a & b
  auto band = ln->add_child(stmts, Lnast_ntype::create_bit_and());
  ln->add_child(band, Lnast_node::create_ref("r1"));
  ln->add_child(band, Lnast_node::create_ref("a"));
  ln->add_child(band, Lnast_node::create_ref("b"));

  // r2 = a | b
  auto bor = ln->add_child(stmts, Lnast_ntype::create_bit_or());
  ln->add_child(bor, Lnast_node::create_ref("r2"));
  ln->add_child(bor, Lnast_node::create_ref("a"));
  ln->add_child(bor, Lnast_node::create_ref("b"));

  // r3 = a and b
  auto land = ln->add_child(stmts, Lnast_ntype::create_log_and());
  ln->add_child(land, Lnast_node::create_ref("r3"));
  ln->add_child(land, Lnast_node::create_ref("a"));
  ln->add_child(land, Lnast_node::create_ref("b"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find('&'), std::string::npos) << "bit_and missing: " << output;
  EXPECT_NE(output.find('|'), std::string::npos) << "bit_or missing: " << output;
  EXPECT_NE(output.find(" and "), std::string::npos) << "log_and missing: " << output;
  // Must not use call form
  EXPECT_EQ(output.find("bit_and("), std::string::npos) << output;
  EXPECT_EQ(output.find("log_and("), std::string::npos) << output;
}

// ── Test 12: tuple_add emits (a, b) form ─────────────────────────────────────
TEST(LnastPrpWriter, TupleAddEmitted) {
  auto ln = std::make_shared<Lnast>("tuple_test");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  // t = (a, b)
  auto tadd = ln->add_child(stmts, Lnast_ntype::create_tuple_add());
  ln->add_child(tadd, Lnast_node::create_ref("t"));
  ln->add_child(tadd, Lnast_node::create_ref("a"));
  ln->add_child(tadd, Lnast_node::create_ref("b"));

  auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find('('), std::string::npos) << "tuple parens missing: " << output;
  EXPECT_NE(output.find('a'), std::string::npos) << output;
  EXPECT_NE(output.find('b'), std::string::npos) << output;
  // Must not use call form
  EXPECT_EQ(output.find("tuple_add("), std::string::npos) << output;
}

// ── Round-trip helpers (Pyrope 3.0 → prp2lnast → uPass → Lnast_prp_writer) ──
//
// These tests exercise the full pipeline: real .prp source is written to a
// temp file, parsed by Prp2lnast into an LNAST, optimised by uPass, and then
// serialised back to Pyrope 3.0 text by Lnast_prp_writer.  They verify that
// the writer can consume parser-generated LNASTs without crashing and that the
// expected high-level output properties hold.

// Write `src` to $TEST_TMPDIR/<name>.prp and return the path.
static std::string write_prp(std::string_view name, std::string_view src) {
  const char* tmpdir = std::getenv("TEST_TMPDIR");
  std::string path = (tmpdir ? std::string(tmpdir) : std::string("/tmp")) + "/" + std::string(name) + ".prp";
  std::ofstream f(path);
  f << src;
  return path;
}

// Parse a .prp file → run uPass → emit Pyrope 3.0 text.
static std::string round_trip(std::string_view name, std::string_view src, const std::vector<std::string>& passes = {"noop"}) {
  auto path = write_prp(name, src);
  Prp2lnast converter(path, std::string(name));
  auto ln = converter.get_lnast();

  // Prp2lnast streams each named lambda directly into its final per-function
  // LNAST. Production publishes these siblings before pass.upass; mirror that
  // handoff here instead of running the writer on the intentionally empty file
  // wrapper. The round-trip cases below contain at most one named lambda.
  auto streamed = ln->take_streamed_lambdas();
  if (!streamed.empty()) {
    EXPECT_EQ(streamed.size(), 1u);
    ln = std::move(streamed.front());
  }

  auto lm = std::make_shared<upass::Lnast_manager>(ln);
  uPass_runner runner(lm, passes);
  runner.run();
  auto staging = runner.take_staging();
  if (!staging) {
    return "";
  }

  std::ostringstream oss;
  Lnast_prp_writer writer(oss, staging);
  writer.write_all();
  return oss.str();
}

TEST(LnastPrpWriter, FillRequiresExactDestinationWidth) {
  const auto output = round_trip("rt_fill", R"prp(
pub comb rt_fill() -> (full:U9, part:U9, neg:S8, flag:Bool) {
  full = 0ub?????????
  part = 0ub????
  neg = 0b?
  flag = 0b?
}
)prp");
  EXPECT_NE(output.find("full = 0b?"), std::string::npos) << output;
  EXPECT_NE(output.find("part = 0ub????"), std::string::npos) << output;
  EXPECT_NE(output.find("neg = 0b?"), std::string::npos) << output;
  EXPECT_NE(output.find("flag = 0b?"), std::string::npos) << output;
}

TEST(LnastPrpWriter, RegisterFillInsideRequiredHold) {
  const auto output = round_trip("rt_hold", R"prp(
pub mod rt_hold(clk:Clock, rst:Reset, advance:Bool, valid:Bool, d:S8, a:U8) -> (q:S8@[], y:U8@[]) {
  reg payload:S8:[clock_pin=clk, reset_pin=rst] = -11
  reg part:U8:[clock_pin=clk, reset_pin=rst] = 0
  if advance {
    payload = if valid { d } else { 0b? }
    part = if valid { 0ub???? } else { a }
  }
  q = payload
  y = part
}
)prp");
  EXPECT_NE(output.find("if valid { d } else { 0b? }"), std::string::npos) << output;
  EXPECT_NE(output.find("0ub????"), std::string::npos) << output;
}

TEST(LnastPrpWriter, UnknownSignOnlyOnSignedDestination) {
  const auto output = round_trip("rt_sign", R"prp(
pub comb rt_sign(x:U8) -> (a:S8, b:U8) {
  a = 0sb?
  mut t = 0sb?
  b = (x & t)#[0..=7]
}
)prp");
  EXPECT_NE(output.find("a = 0sb?"), std::string::npos) << output;
  EXPECT_NE(output.find("0ub?#sext[0..=0]"), std::string::npos) << output;
  EXPECT_EQ(output.find("0sb?"), output.rfind("0sb?")) << output;
  EXPECT_FALSE(round_trip("rt_sign", output).empty());
}

TEST(LnastPrpWriter, FillUsesSelectedWidth) {
  const auto output = round_trip("rt_lane", R"prp(
pub comb rt_lane(d:U32) -> (q:U32) {
  mut x:U32 = d
  x#[3..<15] = 0ub????????????
  x#[16..<28] = 0ub????
  q = x
}
)prp");
  EXPECT_NE(output.find("#[3..<15] = 0b?"), std::string::npos) << output;
  EXPECT_NE(output.find("#[16..<28] = 0ub????"), std::string::npos) << output;
}

TEST(LnastPrpWriter, HoistedFillUsesDeclaredWidth) {
  const auto output = round_trip("rt_nested", R"prp(
pub comb rt_nested(en:Bool) -> (a:U9, b:U9, c:S9) {
  a = 0
  b = 0
  c = 0
  if en {
    mut full:U9 = 0ub?????????
    mut part:U9 = 0ub????
    mut neg:S9 = 0sb?????????
    a = full
    b = part
    c = neg
  }
}
)prp");
  EXPECT_LT(output.find("mut full:U9"), output.find("if en")) << output;
  EXPECT_NE(output.find("full = 0b?"), std::string::npos) << output;
  EXPECT_NE(output.find("part = 0ub????"), std::string::npos) << output;
  EXPECT_NE(output.find("neg = 0b?"), std::string::npos) << output;
}

// ── Test 13: round-trip — comb block with params emits as a lambda ───────────
// A comb block with parameters is represented as a func_def node in LNAST.
// write_func_def() now serialises it back as a `comb name(...) -> (...) { body }`
// lambda (it is no longer a TODO stub).  This test verifies:
//   1. The round-trip does not crash.
//   2. The lambda header + body are emitted, with no leftover TODO marker.
TEST(LnastPrpWriter, RoundTripCombWithParamsIsFuncDef) {
  const char* src = R"prp(
comb rt_simple(a) -> (out) {
  out = a
}
)prp";

  auto output = round_trip("rt_simple", src, {"noop"});
  ASSERT_FALSE(output.empty()) << "round-trip produced no output";
  EXPECT_EQ(output.find("TODO"), std::string::npos) << "func_def must no longer emit a TODO stub:\n" << output;
  EXPECT_NE(output.find("comb rt_simple"), std::string::npos) << "lambda header missing:\n" << output;
  EXPECT_NE(output.find("-> (out"), std::string::npos) << "output port list missing:\n" << output;
  EXPECT_NE(output.find("out = a"), std::string::npos) << "lambda body missing:\n" << output;
}

// ── Test 14: round-trip — constprop folds arithmetic, no raw + in output ──────
// `const a = 2 + 3` at FILE SCOPE — constprop folds the plus and DCEs the tmp.
// (The code must be at file scope, not inside a lambda: constprop does not run
// inside an uninstantiated func_def body, so a `comb` wrapper would re-emit the
// `2 + 3` verbatim.)  The emitted Pyrope must not contain a bare `+` operator.
TEST(LnastPrpWriter, RoundTripConstpropFoldsArith) {
  const char* src = R"prp(
const a = 2 + 3
cassert(a == 5)
)prp";

  auto output = round_trip("rt_fold", src, {"constprop"});
  // The key invariant is that constprop folds `2 + 3` — no bare `+` survives.
  EXPECT_EQ(output.find(" + "), std::string::npos) << "unexpected `+` in output (should be folded):\n" << output;
}

// ── Test 16: attr_set type annotation is suppressed, not emitted ─────────────
// prp2lnast emits `attr_set x type mut` before every `mut x = …` assignment.
// These nodes are LNAST-internal bookkeeping.  If the assignment is DCE'd and
// only the bare attr_set survives, the writer must emit nothing (not `x.type = mut`).
TEST(LnastPrpWriter, AttrSetTypeAnnotationSuppressed) {
  // Build:  top → stmts → attr_set(ref:x, const:'type', const:'mut')
  auto ln = std::make_shared<Lnast>("suppress_attr");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());
  auto aset = ln->add_child(stmts, Lnast_ntype::create_attr_set());
  ln->add_child(aset, Lnast_node::create_ref("x"));
  ln->add_child(aset, Lnast_node::create_const("type"));
  ln->add_child(aset, Lnast_node::create_const("mut"));

  auto output = run_and_emit(ln, {"noop"});
  // Must not emit x.type = mut — that is not valid Pyrope.
  EXPECT_EQ(output.find("x.type"), std::string::npos) << "attr_set type annotation leaked into output:\n" << output;
  EXPECT_EQ(output.find("= mut"), std::string::npos) << "attr_set type annotation leaked into output:\n" << output;
}

// Register attributes annotate storage; they do not overwrite its next-state
// value. In slang-origin LNAST the clock_pin attr can follow the constant din
// store, as it does for an async-assert/sync-deassert reset synchronizer. The
// dead-init scan must therefore keep `rst_q = 1` rather than mistake the later
// attr_set for a second value definition.
TEST(LnastPrpWriter, RegisterAttrDoesNotKillConstantStore) {
  auto ln = std::make_shared<Lnast>("reg_attr_after_store");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto decl = ln->add_child(stmts, Lnast_ntype::create_declare());
  ln->add_child(decl, Lnast_node::create_ref("rst_q"));
  auto type = ln->add_child(decl, Lnast_ntype::create_prim_type_int());
  ln->add_child(type, Lnast_node::create_const("1"));
  ln->add_child(type, Lnast_node::create_const("0"));
  ln->add_child(decl, Lnast_node::create_const("reg"));
  ln->add_child(decl, Lnast_node::create_const("nil"));

  auto store = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(store, Lnast_node::create_ref("rst_q"));
  ln->add_child(store, Lnast_node::create_const("1"));

  auto clock_attr = ln->add_child(stmts, Lnast_ntype::create_attr_set());
  ln->add_child(clock_attr, Lnast_node::create_ref("rst_q"));
  ln->add_child(clock_attr, Lnast_node::create_const("clock_pin"));
  ln->add_child(clock_attr, Lnast_node::create_ref("clk_i"));

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("rst_q = 1"), std::string::npos) << "register din store was dropped:\n" << output;
}

// An INDEXED store `o[s] = c` is a read-modify-write: every lane it does not
// select keeps the value the earlier whole-array seed gave it. The dead-init
// scan must not count it as a full overwrite of `o`; dropping `o = 3` leaves
// the other lanes undriven (or, worse, silently changes their value).
TEST(LnastPrpWriter, IndexedStoreDoesNotKillWholeSeed) {
  auto ln = std::make_shared<Lnast>("indexed_after_seed");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto seed = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(seed, Lnast_node::create_ref("o"));
  ln->add_child(seed, Lnast_node::create_const("3"));

  auto lane = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(lane, Lnast_node::create_ref("o"));
  ln->add_child(lane, Lnast_node::create_ref("s"));
  ln->add_child(lane, Lnast_node::create_ref("c"));

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("o = 3"), std::string::npos) << "whole-array seed before an indexed store was dropped:\n" << output;
  EXPECT_NE(output.find("o[s] = c"), std::string::npos) << output;
}

// A plain whole-value redefinition still supersedes an unread constant seed.
TEST(LnastPrpWriter, WholeStoreStillKillsUnreadSeed) {
  auto ln = std::make_shared<Lnast>("whole_after_seed");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto seed = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(seed, Lnast_node::create_ref("o"));
  ln->add_child(seed, Lnast_node::create_const("3"));

  auto whole = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(whole, Lnast_node::create_ref("o"));
  ln->add_child(whole, Lnast_node::create_ref("c"));

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_EQ(output.find("= 3"), std::string::npos) << "dead seed survived:\n" << output;
  EXPECT_NE(output.find("o = c"), std::string::npos) << output;
}

// A concat lane is a fixed-width bit window, even when its source is signed or
// its selected top bit is one. The writer must make each re-emitted lane
// unsigned before the shift/OR pack; otherwise Pyrope sign-extends the low lane
// across the lanes above it (the Minion 33+32-bit sign-extension concat).
TEST(LnastPrpWriter, ConcatPackMakesEveryLaneUnsigned) {
  auto ln = std::make_shared<Lnast>("concat_unsigned_lanes");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto concat = ln->add_child(stmts, Lnast_ntype::create_concat());
  ln->add_child(concat, Lnast_node::create_ref("z"));
  ln->add_child(concat, Lnast_node::create_ref("hi"));
  ln->add_child(concat, Lnast_node::create_const("33"));
  ln->add_child(concat, Lnast_node::create_ref("lo"));
  ln->add_child(concat, Lnast_node::create_const("32"));

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("Unsigned((hi)#[0..=32]) << 32"), std::string::npos) << output;
  EXPECT_NE(output.find("Unsigned((lo)#[0..=31])"), std::string::npos) << output;
  EXPECT_EQ(output.find(" & 4294967295"), std::string::npos) << output;
}

// A replicated one-bit lane is a constant mask selected by that bit. Keeping
// this compact avoids generating a long shift/OR chain for RTL `{N{enable}}`
// masks while preserving the exact packed value.
TEST(LnastPrpWriter, ConcatReplicationStaysCompact) {
  auto ln = std::make_shared<Lnast>("concat_repeated_bit");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto concat = ln->add_child(stmts, Lnast_ntype::create_concat());
  ln->add_child(concat, Lnast_node::create_ref("mask"));
  for (int i = 0; i < 66; ++i) {
    ln->add_child(concat, Lnast_node::create_ref("enable"));
    ln->add_child(concat, Lnast_node::create_const("1"));
  }

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("if Unsigned((enable)#[0]) != 0"), std::string::npos) << output;
  EXPECT_NE(output.find("0x00000000000000003ffffffffffffffff"), std::string::npos) << output;
  EXPECT_EQ(output.find("enable <<"), std::string::npos) << output;
}

// A lane whose value is already proven to sit in its window needs neither the
// window mask nor the `unsigned()` reinterpret, and a lane that is a constant
// ZERO contributes nothing to the pack at all — its window still rides in the
// widths of the lanes below it. `{1'b0, x[31:0]}` is therefore just `x#[0..=31]`.
TEST(LnastPrpWriter, ConcatDropsProvenLaneMaskAndZeroLane) {
  auto ln = std::make_shared<Lnast>("concat_proven_lanes");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto gm = ln->add_child(stmts, Lnast_ntype::create_get_mask());  // lo = x#[0..=31]
  ln->add_child(gm, Lnast_node::create_ref("lo"));
  ln->add_child(gm, Lnast_node::create_ref("x"));
  ln->add_child(gm, Lnast_node::create_const("0"));
  ln->add_child(gm, Lnast_node::create_const("32"));

  auto concat = ln->add_child(stmts, Lnast_ntype::create_concat());
  ln->add_child(concat, Lnast_node::create_ref("z"));
  ln->add_child(concat, Lnast_node::create_const("0"));  // 1-bit zero lane
  ln->add_child(concat, Lnast_node::create_const("1"));
  ln->add_child(concat, Lnast_node::create_ref("lo"));  // 32-bit lane, proven 32 bits
  ln->add_child(concat, Lnast_node::create_const("32"));

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("z = lo"), std::string::npos) << output;  // the whole pack IS the low lane
  EXPECT_EQ(output.find("Unsigned"), std::string::npos) << output;
  EXPECT_EQ(output.find("<<"), std::string::npos) << output;
}

// A one-bit window is spelled `x#[N]`, never `x#[N..=N]`.
TEST(LnastPrpWriter, SingleBitRangeIsSpelledWithoutRange) {
  auto ln = std::make_shared<Lnast>("one_bit_select");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto gm = ln->add_child(stmts, Lnast_ntype::create_get_mask());
  ln->add_child(gm, Lnast_node::create_ref("b"));
  ln->add_child(gm, Lnast_node::create_ref("x"));
  ln->add_child(gm, Lnast_node::create_const("3"));  // bit 3 only

  auto store = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(store, Lnast_node::create_ref("out"));
  ln->add_child(store, Lnast_node::create_ref("b"));

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("x#[3]"), std::string::npos) << output;
  EXPECT_EQ(output.find("#[3..=3]"), std::string::npos) << output;
}

// ── Test 15: round-trip — if(true) branch is pruned by constprop ─────────────
// `if true { out = 1 } else { out = 2 }` at FILE SCOPE — constprop prunes the
// dead else (the code is at file scope so constprop runs on it; inside a
// lambda body it would be re-emitted verbatim).  No `if` keyword must survive.
TEST(LnastPrpWriter, RoundTripIfTruePruned) {
  const char* src = R"prp(
mut out = 0
if true {
  out = 1
} else {
  out = 2
}
)prp";

  auto output = round_trip("rt_if", src, {"constprop"});
  ASSERT_FALSE(output.empty()) << "round-trip produced no output";
  // The key invariant is that constprop prunes the dead else-branch — no "if".
  EXPECT_EQ(output.find("if "), std::string::npos) << "if should be pruned but still present:\n" << output;
}

// A timecheck can be grouped well before its store.  The writer indexes the
// immutable statement sequence once; unrelated intervening stores must neither
// lose the annotation nor require a per-store scan from the block's beginning.
TEST(LnastPrpWriter, GroupedTimecheckReattachesToStore) {
  auto ln = std::make_shared<Lnast>("grouped_timecheck");
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());

  auto check = ln->add_child(stmts, Lnast_ntype::create_timecheck());
  ln->add_child(check, Lnast_node::create_ref("src"));
  ln->add_child(check, Lnast_node::create_const("2"));
  ln->add_child(check, Lnast_node::create_const("2"));

  for (int i = 0; i < 64; ++i) {
    auto store = ln->add_child(stmts, Lnast_ntype::create_store());
    ln->add_child(store, Lnast_node::create_ref("unrelated_" + std::to_string(i)));
    ln->add_child(store, Lnast_node::create_const(std::to_string(i)));
  }

  auto store = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(store, Lnast_node::create_ref("out"));
  ln->add_child(store, Lnast_node::create_ref("src"));

  const auto output = run_and_emit(ln, {"noop"});
  EXPECT_NE(output.find("out = src@[2]"), std::string::npos) << output;
}

// A Pyrope `reg e:U8 = nil` is an EMPTY register (a valid bit
// when `.[valid]` is read); the bare `reg e:U8` is the raw register. The writer
// must keep `= nil` or a write/recompile round trip silently turns the empty
// register into a raw one. A Verilog-origin unit's nil is the reader's "no
// initializer" sentinel and keeps the bare form.
static std::shared_ptr<Lnast> make_nil_reg_lnast(bool verilog_origin) {
  auto ln = std::make_shared<Lnast>("nil_reg");
  ln->set_verilog_origin(verilog_origin);
  ln->set_root(Lnast_ntype::create_top());
  auto stmts = ln->add_child(ln->get_root(), Lnast_ntype::create_stmts());
  auto decl = ln->add_child(stmts, Lnast_ntype::create_declare());
  ln->add_child(decl, Lnast_node::create_ref("e"));
  auto type = ln->add_child(decl, Lnast_ntype::create_prim_type_int());
  ln->add_child(type, Lnast_node::create_const("255"));
  ln->add_child(type, Lnast_node::create_const("0"));
  ln->add_child(decl, Lnast_node::create_const("reg"));
  ln->add_child(decl, Lnast_node::create_const("nil"));
  auto store = ln->add_child(stmts, Lnast_ntype::create_store());
  ln->add_child(store, Lnast_node::create_ref("e"));
  ln->add_child(store, Lnast_node::create_ref("din"));
  return ln;
}

// run_and_emit, keeping the unit flags the writer reads: the runner's staging
// tree is a fresh Lnast, while pass.prp_writer hands the writer the unit (whose
// body the staging replaces) with its origin and opt-out flags.
static std::string run_and_emit_with_flags(const std::shared_ptr<Lnast>& ln) {
  auto lm = std::make_shared<upass::Lnast_manager>(ln);
  uPass_runner runner(lm, {"noop"});
  runner.run();
  auto staging = runner.take_staging();
  if (!staging) {
    return "";
  }
  staging->set_verilog_origin(ln->is_verilog_origin());
  staging->set_skip_validcheck(ln->get_skip_validcheck());
  std::ostringstream oss;
  Lnast_prp_writer writer(oss, staging);
  writer.write_all();
  return oss.str();
}

TEST(LnastPrpWriter, EmptyRegisterKeepsNilInitializer) {
  const auto output = run_and_emit_with_flags(make_nil_reg_lnast(false));
  EXPECT_NE(output.find("reg e"), std::string::npos) << output;
  EXPECT_NE(output.find("= nil"), std::string::npos) << "`reg e = nil` lost its initializer (bare = raw register):\n" << output;
}

// Owner ruling R-C (2026-11-29): a bare `reg e:T` is the error reg-needs-init,
// so a Verilog-origin raw register (no reset) is written with the explicit raw
// spelling, never bare and never `= nil` (an empty register).
TEST(LnastPrpWriter, VerilogOriginNilRegisterIsRaw) {
  const auto output = run_and_emit_with_flags(make_nil_reg_lnast(true));
  EXPECT_NE(output.find("reg e"), std::string::npos) << output;
  EXPECT_EQ(output.find("= nil"), std::string::npos) << "a Verilog-origin raw register is not an empty register:\n" << output;
  EXPECT_NE(output.find("reset_pin=false] = 0b?"), std::string::npos) << "a raw register is written explicitly:\n" << output;
}
