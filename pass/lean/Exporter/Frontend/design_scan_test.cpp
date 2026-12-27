// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_scan.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <tuple>

#include "certificate_ir.hpp"
#include "comb_array_lower.hpp"
#include "design_io_meta.hpp"
#include "emit_dcert.hpp"
#include "emit_design_cert.hpp"
#include "graph_access.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "lean_format.hpp"
#include "loop_realize.hpp"
#include "memory_ports.hpp"
#include "node_util.hpp"
#include "reduce_lower.hpp"

namespace lean_export {
namespace {
using livehd::graph_util::create_typed_node;
using livehd::graph_util::set_bits;

struct Memory_info_result {
  bool is_rom = false;
  std::vector<std::string> entries;
};

// A Memory node as pass.bitwidth leaves it: every port address proven inside
// [0, size) (Bitwidth::check_mem_address). pass.lean writes no certificate for a
// memory without that mark (UnprovenMemoryIsRefused).
auto create_proven_memory(auto& g) {
  auto m = create_typed_node(g, Ntype_op::Memory);
  m.attr(livehd::attrs::mem_address_proven).set(uint32_t{1});
  return m;
}
TEST(DesignScan, OwnsPinsAndPreservesPortDeclarationRoots) {
  DesignScan design;
  {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_owned");
    auto io = lib.create_io("owned");
    io->add_input("b", 1);
    io->set_bits("b", 8);
    io->add_input("a", 2);
    io->set_bits("a", 8);
    io->add_output("z", 1);
    io->set_bits("z", 8);
    io->add_output("y", 2);
    io->set_bits("y", 8);
    auto g = io->create_graph();
    auto first = create_typed_node(*g, Ntype_op::And);
    auto second = create_typed_node(*g, Ntype_op::Or);
    set_bits(first.create_driver_pin(0), 8);
    set_bits(second.create_driver_pin(0), 8);
    g->get_input_pin("a").connect_sink(first.create_sink_pin(0));
    g->get_input_pin("b").connect_sink(first.create_sink_pin(1));
    first.create_driver_pin(0).connect_sink(g->get_output_pin("z"));
    first.create_driver_pin(0).connect_sink(second.create_sink_pin(0));
    second.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    design = scan_design(*g, {});
    EXPECT_EQ(design.inputs[0].name, "a");
    EXPECT_EQ(design.inputs[0].id, 2000000001);
    EXPECT_EQ(design.outputs[0].name, "y");
    EXPECT_EQ(design.roots[0].id, first.get_debug_nid());
    EXPECT_EQ(design.nodes[0].op, ScanOp::And);
    // Mutating the graph after scanning must not affect certificate building.
    set_bits(first.create_driver_pin(0), 16);
  }
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.nodes.size(), 2);
  EXPECT_EQ(cert.nodes[0].width, 8);
  std::ostringstream text;
  emit_design_cert(design, cert, text);
  EXPECT_NE(text.str().find("owned_designCert"), std::string::npos);
}
TEST(DesignScan, BankedSumPreservesEveryOperandIncludingDuplicates) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_banked_sum");
  auto io = lib.create_io("banked_sum");
  io->add_output("y", 1);
  io->set_bits("y", 8);
  auto g = io->create_graph();
  auto sum = create_typed_node(*g, Ntype_op::Sum);
  set_bits(sum.create_driver_pin(0), 8);
  // Non-dense, deliberately interleaved slots: 10 + 10 + 30 - 7 - 2 = 41.
  // Both tens share a constant-pool pin but must remain two dependencies.
  for (const auto& [port, value] : std::vector<std::pair<int, int>>{
           {4, 30},
           {3,  2},
           {0, 10},
           {7,  7},
           {2, 10}
  }) {
    livehd::graph_util::create_const(*g, *Dlop::create_integer(value)).connect_sink(sum.create_sink_pin(port));
  }
  sum.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.nodes.size(), 1);
  const auto& n = cert.nodes[0];
  EXPECT_EQ(n.op.kind, Operation::Sum);
  ASSERT_EQ(n.op.parameter, 3);
  ASSERT_EQ(n.deps.size(), 5);
  int result = 0;
  for (size_t i = 0; i < n.deps.size(); ++i) {
    const auto it = std::find_if(cert.sources.begin(), cert.sources.end(), [&](const Source& source) { return source.id == n.deps[i]; });
    ASSERT_NE(it, cert.sources.end());
    result += (i < n.op.parameter ? 1 : -1) * std::stoi(it->const_int);
  }
  EXPECT_EQ(result, 41);
  if (const char* path = std::getenv("LHD_LEAN_BANKED_SUM_FIXTURE")) {
    std::ofstream out(path);
    emit_design_cert(design, cert, out);
    out << R"(
example : bv_uint ((banked_sum_step #[] ⟨#[], #[]⟩).outputs[0]!) = 41 := by decide +kernel
)";
    ASSERT_TRUE(out.good());
  }
}
// Master's exporter refuses a malformed arity of these four by name
// (pass_lean.cpp: "Div/LT-GT/SHL/SRA node n_… is not binary"). The shared scan
// boundary carries that refusal now, so both the legacy emitters and the
// verified-compiler exporter inherit it.
//
// This is not hypothetical for the comparisons: LT and GT are two-banked, so
// upstream can represent a folded comparison, while Op_ULT/SLT/UGT/SGT take
// exactly two dependencies. Without the refusal a three-operand LT emits a
// three-dependency certificate node whose extra operand the model cannot mean,
// and nothing reports it.
TEST(DesignScan, MalformedBinaryArityIsRefused) {
  int fixture = 0;
  for (const auto op : {Ntype_op::Div, Ntype_op::LT, Ntype_op::GT, Ntype_op::SHL, Ntype_op::SRA}) {
    for (const int operands : {2, 3}) {
      auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_arity_" + std::to_string(fixture++));
      auto io = lib.create_io("arity");
      io->add_output("y", 1);
      io->set_bits("y", 8);
      auto g = io->create_graph();
      auto node = create_typed_node(*g, op);
      set_bits(node.create_driver_pin(0), 8);
      for (int slot = 0; slot < operands; ++slot) {
        livehd::graph_util::create_const(*g, *Dlop::create_integer(slot + 1)).connect_sink(node.create_sink_pin(slot));
      }
      node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
      if (operands == 2) {
        EXPECT_NO_THROW(scan_design(*g, {})) << Ntype::get_name(op) << " must still accept its binary form";
      } else {
        EXPECT_THROW(scan_design(*g, {}), std::runtime_error) << Ntype::get_name(op) << " must refuse a non-binary arity";
      }
    }
  }
}

// The refusal must name EVERY unsupported operator in the design, not the one
// the walk reached first. Sizing the remaining port work from a first-refusal
// diagnostic is what makes "lowering operator X unblocks N designs" unknowable:
// a second unsupported operator behind the first is never reached, so it is
// never counted.
TEST(DesignScan, UnsupportedOperatorRefusalNamesTheWholeCensus) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_census");
  auto io = lib.create_io("census");
  io->add_input("d", 1);
  io->set_bits("d", 8);
  io->add_output("y", 1);
  io->set_bits("y", 8);
  auto g = io->create_graph();
  auto rem = create_typed_node(*g, Ntype_op::Rem);
  auto pop = create_typed_node(*g, Ntype_op::Popcount);
  set_bits(rem.create_driver_pin(0), 8);
  set_bits(pop.create_driver_pin(0), 8);
  // A VARIABLE divisor: Rem by a nonzero constant is lowered, so only this
  // form is still unsupported.
  livehd::graph_util::create_const(*g, *Dlop::create_integer(3)).connect_sink(rem.create_sink_pin(0));
  g->get_input_pin("d").connect_sink(rem.create_sink_pin(1));
  for (int slot = 0; slot < 2; ++slot) {
    livehd::graph_util::create_const(*g, *Dlop::create_integer(slot + 5)).connect_sink(pop.create_sink_pin(slot));
  }
  auto combine = create_typed_node(*g, Ntype_op::Or);
  set_bits(combine.create_driver_pin(0), 8);
  rem.create_driver_pin(0).connect_sink(combine.create_sink_pin(0));
  pop.create_driver_pin(0).connect_sink(combine.create_sink_pin(1));
  combine.create_driver_pin(0).connect_sink(g->get_output_pin("y"));

  try {
    scan_design(*g, {});
    FAIL() << "a design with two unsupported operators must be refused";
  } catch (const std::runtime_error& e) {
    const std::string msg = e.what();
    EXPECT_NE(msg.find(Ntype::get_name(Ntype_op::Rem)), std::string::npos) << msg;
    EXPECT_NE(msg.find(Ntype::get_name(Ntype_op::Popcount)), std::string::npos) << msg;
  }
}

// `a % c` with c a nonzero constant lowers to `a - (a / c) * c`: a Div whose
// quotient cannot wrap (at least width(a)+1 bits), a Mult and a Sum at the Rem
// width, the Sum keeping the Rem's id. A zero divisor stays refused.
TEST(DesignScan, RemByConstantLowersToDivMultSum) {
  for (const int divisor : {5, 0}) {
    SCOPED_TRACE(divisor);
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_rem_" + std::to_string(divisor));
    auto io = lib.create_io("remk");
    io->add_input("a", 1);
    io->set_bits("a", 8);
    io->add_output("y", 1);
    io->set_bits("y", 8);
    auto g = io->create_graph();
    auto rem = create_typed_node(*g, Ntype_op::Rem);
    set_bits(rem.create_driver_pin(0), 8);
    g->get_input_pin("a").connect_sink(rem.create_sink_pin(0));
    livehd::graph_util::create_const(*g, *Dlop::create_integer(divisor)).connect_sink(rem.create_sink_pin(1));
    rem.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    if (divisor == 0) {
      try {
        scan_design(*g, {});
        FAIL() << "a zero divisor must be refused";
      } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("only a nonzero CONSTANT divisor"), std::string::npos) << e.what();
      }
      continue;
    }
    const auto design = scan_design(*g, {});
    const auto find = [&](ScanOp op) { return std::find_if(design.nodes.begin(), design.nodes.end(), [&](const DesignNode& n) { return n.op == op; }); };
    const auto div = find(ScanOp::Div), mul = find(ScanOp::Mult), sum = find(ScanOp::Sum);
    ASSERT_NE(div, design.nodes.end());
    ASSERT_NE(mul, design.nodes.end());
    ASSERT_NE(sum, design.nodes.end());
    EXPECT_GE(div->width, 9u);
    EXPECT_EQ(mul->width, 8u);
    EXPECT_EQ(sum->width, 8u);
    EXPECT_EQ(sum->id, static_cast<uint32_t>(rem.get_debug_nid()));
    ASSERT_EQ(mul->operands.size(), 2u);
    EXPECT_EQ(mul->operands[0].driver.id, div->id);
    ASSERT_EQ(sum->operands.size(), 2u);
    EXPECT_EQ(sum->operands[1].bank, 1u);  // subtracted
    EXPECT_EQ(sum->operands[1].driver.id, mul->id);
  }
}

// `a % (s ? k1 : k2)` with an UNSIGNED Mux of positive constants can never
// divide by zero, so it lowers like a constant divisor (SoomRV PrefetchIssuer:
// `addr % (c ? 1 : 2)`). A Mux with a zero arm, or a signed one, stays refused.
TEST(DesignScan, RemByMuxOfPositiveConstantsLowers) {
  struct Case {
    int k1, k2;
    bool is_signed;
    bool lowers;
  };
  for (const auto& c : {
           Case{1, 2, false,  true},
           Case{0, 2, false, false},
           Case{1, 2,  true, false}
  }) {
    SCOPED_TRACE(std::to_string(c.k1) + "," + std::to_string(c.k2) + (c.is_signed ? ",signed" : ""));
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_remmux_" + std::to_string(c.k1) + std::to_string(c.k2) + (c.is_signed ? "s" : "u"));
    auto io = lib.create_io("remmux");
    io->add_input("a", 1);
    io->set_bits("a", 8);
    io->add_input("s", 2);
    io->set_bits("s", 1);
    io->add_output("y", 3);
    io->set_bits("y", 8);
    auto g = io->create_graph();
    auto mux = create_typed_node(*g, Ntype_op::Mux);
    auto md = mux.create_driver_pin(0);
    set_bits(md, 3);
    if (c.is_signed) {
      livehd::graph_util::set_sign(md);
    }
    g->get_input_pin("s").connect_sink(mux.create_sink_pin(0));
    livehd::graph_util::create_const(*g, *Dlop::create_integer(c.k1)).connect_sink(mux.create_sink_pin(1));
    livehd::graph_util::create_const(*g, *Dlop::create_integer(c.k2)).connect_sink(mux.create_sink_pin(2));
    auto rem = create_typed_node(*g, Ntype_op::Rem);
    set_bits(rem.create_driver_pin(0), 8);
    g->get_input_pin("a").connect_sink(rem.create_sink_pin(0));
    md.connect_sink(rem.create_sink_pin(1));
    rem.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    if (!c.lowers) {
      try {
        scan_design(*g, {});
        FAIL() << "a divisor that can be zero (or a signed mux) must be refused";
      } catch (const std::runtime_error& e) {
        EXPECT_NE(std::string(e.what()).find("only a nonzero CONSTANT divisor"), std::string::npos) << e.what();
      }
      continue;
    }
    const auto design = scan_design(*g, {});
    const auto div = std::find_if(design.nodes.begin(), design.nodes.end(), [](const DesignNode& n) { return n.op == ScanOp::Div; });
    const auto sum = std::find_if(design.nodes.begin(), design.nodes.end(), [](const DesignNode& n) { return n.op == ScanOp::Sum; });
    ASSERT_NE(div, design.nodes.end());
    ASSERT_NE(sum, design.nodes.end());
    EXPECT_EQ(sum->id, static_cast<uint32_t>(rem.get_debug_nid()));
    ASSERT_EQ(div->operands.size(), 2u);
    EXPECT_EQ(div->operands[1].driver.id, static_cast<uint32_t>(mux.get_debug_nid()));  // the Mux is the divisor
  }
}

namespace {
// Build `arms` (control, value) pairs at dense ascending pids, plus an optional
// trailing default. `hotmux_inputs` asserts that density, so the fixture must
// drive every pid from 0.
hhds::Node_class build_hotmux(hhds::Graph& g, const std::vector<std::pair<int, int>>& arms, std::optional<int> fallback, uint32_t width) {
  auto node = create_typed_node(g, Ntype_op::Hotmux);
  set_bits(node.create_driver_pin(0), width);
  int pid = 0;
  for (const auto& [control, value] : arms) {
    livehd::graph_util::create_const(g, *Dlop::create_integer(control)).connect_sink(node.create_sink_pin(pid++));
    livehd::graph_util::create_const(g, *Dlop::create_integer(value)).connect_sink(node.create_sink_pin(pid++));
  }
  if (fallback) {
    livehd::graph_util::create_const(g, *Dlop::create_integer(*fallback)).connect_sink(node.create_sink_pin(pid));
  }
  return node;
}
}  // namespace

// Hotmux lowers to the existing Mux vocabulary: one Ror predicate per arm and a
// first-active-priority chain, with the OUTERMOST alternative keeping the
// original graph id so existing consumers resolve without a remap.
//
// Control 2 is deliberately multi-bit with bit 0 CLEAR: a predicate that tested
// bit 0 instead of the reduce-OR would select the wrong arm, and no structural
// check would notice.
TEST(DesignScan, HotmuxLowersToPriorityMuxChain) {
  for (const bool explicit_default : {false, true}) {
    auto& lib = livehd::Hhds_graph_library::instance(std::string("lgdb_scan_hotmux_") + (explicit_default ? "def" : "zero"));
    auto io = lib.create_io("hotmux");
    io->add_output("y", 1);
    io->set_bits("y", 8);
    auto g = io->create_graph();
    const auto node = build_hotmux(*g,
                                   {
                                       {0, 11},
                                       {2, 22},
                                       {0, 33}
    },
                                   explicit_default ? std::optional<int>(44) : std::nullopt, 8);
    node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    const auto design = scan_design(*g, {});

    size_t muxes = 0, rors = 0;
    for (const auto& n : design.nodes) {
      muxes += n.op == ScanOp::Mux;
      rors += n.op == ScanOp::Ror;
    }
    EXPECT_EQ(rors, 3u) << "one nonzero predicate per arm";
    EXPECT_EQ(muxes, 3u) << "one alternative per arm";

    const auto outermost = std::find_if(design.nodes.begin(), design.nodes.end(), [&](const DesignNode& n) { return n.id == node.get_debug_nid(); });
    ASSERT_NE(outermost, design.nodes.end()) << "the lowered chain must keep the Hotmux's own id";
    EXPECT_EQ(outermost->op, ScanOp::Mux);
    ASSERT_EQ(outermost->operands.size(), 3u) << "{selector, false value, true value}";
    // Dependency-ordered: every operand of the outermost node is already built.
    for (const auto& operand : outermost->operands) {
      if (operand.driver.kind == PinKind::Node) {
        EXPECT_NE(std::find_if(design.nodes.begin(), outermost, [&](const DesignNode& n) { return n.id == operand.driver.id; }), outermost)
            << "operand " << operand.driver.id << " must precede the node that uses it";
      }
    }
    // The predicate must see EVERY bit of its control. Op_Ror's result width is
    // pinned to 1, and a constant dependency is recorded at the width the arm
    // requests, so feeding a constant control straight into the reduce-OR would
    // truncate it to one bit -- control 2 would read as 0 and that arm could
    // never fire. A structural check alone would not notice, which is why this
    // asserts the recorded SOURCE WIDTH rather than the shape.
    const auto cert = build_certificate(design, {});
    size_t ror_seen = 0;
    for (const auto& n : cert.nodes) {
      ror_seen += n.op.kind == Operation::Ror;
    }
    EXPECT_EQ(ror_seen, 3u) << "every arm must still carry its own predicate";

    // The multi-bit control is the constant 2. Op_Ror's result width is pinned
    // to 1 and a CONSTANT dependency is recorded at the width the consuming arm
    // requests, so feeding it straight into the reduce-OR would store it at one
    // bit: 2 would read as 0 and that arm could never fire. Assert on the
    // recorded source width, because the lowered SHAPE is identical either way.
    const auto control
        = std::find_if(cert.sources.begin(), cert.sources.end(), [](const Source& s) { return s.kind == SourceKind::Const && s.const_int == "2"; });
    ASSERT_NE(control, cert.sources.end()) << "the multi-bit control constant must survive into the certificate";
    EXPECT_GE(control->width, 2u) << "control 2 was stored at " << control->width << " bit(s), so its reduce-OR reads 0";
  }
}

// Value-level oracle for the Hotmux lowering.
//
// The structural test above cannot see a width or priority error: the lowered
// SHAPE is identical whether or not a control is truncated, and it was in fact
// identical through two real defects. This emits a DesignCert whose controls are
// INPUTS, plus independent kernel-decided facts (`decide +kernel`) over concrete input vectors, so
// the lowering is checked by evaluating it rather than by inspecting it.
//
// Cases: no control active (falls to the default), one active, a MULTI-BIT
// control whose bit 0 is clear (the counterexample a bit-0 predicate fails),
// and OVERLAPPING controls (one-hot violated, first-active must win).
//
// Set LHD_LEAN_HOTMUX_FIXTURE to a path; pass/lean/Exporter/Frontend/scripts/hotmux_oracle.sh runs it.
TEST(DesignScan, HotmuxValueOracle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_hotmux_oracle");
  auto io = lib.create_io("hotmux_oracle");
  for (int k = 0; k < 3; ++k) {
    const auto name = "c" + std::to_string(k);
    io->add_input(name, k + 1);
    io->set_bits(name, 2);
  }
  io->add_output("y", 1);
  io->set_bits("y", 8);
  auto g = io->create_graph();
  auto node = create_typed_node(*g, Ntype_op::Hotmux);
  set_bits(node.create_driver_pin(0), 8);
  const std::vector<int> arm_value{11, 22, 33};
  for (int k = 0; k < 3; ++k) {
    g->get_input_pin("c" + std::to_string(k)).connect_sink(node.create_sink_pin(2 * k));
    livehd::graph_util::create_const(*g, *Dlop::create_integer(arm_value[k])).connect_sink(node.create_sink_pin(2 * k + 1));
  }
  livehd::graph_util::create_const(*g, *Dlop::create_integer(44)).connect_sink(node.create_sink_pin(6));
  node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));

  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(design.inputs.size(), 3u);

  const char* path = std::getenv("LHD_LEAN_HOTMUX_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_HOTMUX_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);
  // {control values by NAME} -> expected output. Ordinals are the index in
  // design.inputs (certificate_ir.cpp:14), so the vector is built from the
  // scanned order rather than from the declaration order.
  const std::vector<std::pair<std::vector<int>, int>> cases{
      {{0, 0, 0}, 44}, // nothing active -> the trailing default
      {{0, 2, 0}, 22}, // multi-bit control, bit 0 CLEAR -> arm 1 still fires
      {{1, 1, 0}, 11}, // one-hot VIOLATED -> first active arm wins
      {{0, 0, 3}, 33}, // last arm, multi-bit control
      {{2, 0, 0}, 11}, // multi-bit control on the first arm
  };
  for (const auto& [by_index, expect] : cases) {
    std::ostringstream args;
    for (size_t ordinal = 0; ordinal < design.inputs.size(); ++ordinal) {
      const auto which = design.inputs[ordinal].name.back() - '0';
      args << (ordinal ? ", " : "") << "mk_bv 2 " << by_index[static_cast<size_t>(which)];
    }
    out << "\nexample : bv_uint ((hotmux_oracle_step #[" << args.str() << "] ⟨#[], #[]⟩).outputs[0]!) = " << expect << " := by decide +kernel\n";
  }
  ASSERT_TRUE(out.good());
}

// Variable controls and arms exercise signed extension independently of
// priority selection. The second output has no explicit default.
TEST(DesignScan, HotmuxSignedValueOracle) {
  using namespace livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_hotmux_signed_oracle");
  auto io = lib.create_io("hotmux_signed_oracle");
  const std::vector<std::pair<std::string, uint32_t>> inputs{
      {      "c0", 2},
      {      "c1", 2},
      {      "c2", 2},
      {       "a", 4},
      {       "b", 4},
      {       "v", 5},
      {"fallback", 3}
  };
  for (size_t i = 0; i < inputs.size(); ++i) {
    io->add_input(inputs[i].first, i + 1);
    io->set_bits(inputs[i].first, inputs[i].second);
  }
  io->add_output("explicit_default", 1);
  io->set_bits("explicit_default", 8);
  io->add_output("implicit_zero", 2);
  io->set_bits("implicit_zero", 8);
  auto g = io->create_graph();
  for (const auto& [name, width] : inputs) {
    auto pin = g->get_input_pin(name);
    set_bits(pin, width);
    if (name == "a" || name == "v" || name == "fallback") {
      set_sign(pin);
    } else {
      set_unsign(pin);
    }
  }
  for (const bool fallback : {true, false}) {
    auto node = create_typed_node(*g, Ntype_op::Hotmux);
    set_bits(node.create_driver_pin(0), 8);
    const std::vector<std::string> values{"a", "b", "v"};
    for (size_t i = 0; i < values.size(); ++i) {
      g->get_input_pin("c" + std::to_string(i)).connect_sink(node.create_sink_pin(2 * i));
      g->get_input_pin(values[i]).connect_sink(node.create_sink_pin(2 * i + 1));
    }
    if (fallback) {
      g->get_input_pin("fallback").connect_sink(node.create_sink_pin(6));
    }
    node.create_driver_pin(0).connect_sink(g->get_output_pin(fallback ? "explicit_default" : "implicit_zero"));
  }
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(design.inputs.size(), inputs.size());
  ASSERT_EQ(design.outputs.size(), 2u);
  const char* path = std::getenv("LHD_LEAN_HOTMUX_SIGNED_FIXTURE");
  if (!path) {
    GTEST_SKIP() << "set LHD_LEAN_HOTMUX_SIGNED_FIXTURE to emit the Lean value checks";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);
  struct Case {
    std::vector<int> values;  // c0,c1,c2,a,b,v,fallback; bit patterns, not signed integers
    int explicit_value;
    int implicit_value;
  };
  const std::vector<Case> cases{
      {{0, 0, 0, 12, 12, 16, 6}, 254,   0}, // signed trailing default -2, or implicit zero
      {{0, 2, 0, 12, 12, 16, 6},  12,  12}, // unsigned four-bit arm stays +12
      {{2, 0, 0, 12, 12, 16, 6}, 252, 252}, // signed four-bit arm -4 becomes eight-bit 252
      { {1, 1, 0, 8, 15, 16, 6}, 248, 248}, // first active wins with signed minimum -8
      {{0, 0, 3, 12, 12, 16, 6}, 240, 240}, // signed five-bit minimum -16
      {{0, 0, 2, 12, 12, 15, 6},  15,  15}, // positive signed arm
      { {1, 0, 0, 7, 12, 16, 6},   7,   7}, // positive first arm
      {{0, 0, 0, 12, 12, 16, 3},   3,   0}, // positive signed default
  };
  for (const auto& c : cases) {
    std::ostringstream args;
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      const auto& input = design.inputs[i];
      const auto found = std::find_if(inputs.begin(), inputs.end(), [&](const auto& p) { return p.first == input.name; });
      ASSERT_NE(found, inputs.end());
      args << (i ? ", " : "") << "mk_bv " << input.width << " " << c.values[std::distance(inputs.begin(), found)];
    }
    for (size_t i = 0; i < design.outputs.size(); ++i) {
      const auto& name = design.outputs[i].name;
      ASSERT_TRUE(name == "explicit_default" || name == "implicit_zero");
      out << "\nexample : bv_uint ((hotmux_signed_oracle_step #[" << args.str() << "] ⟨#[], #[]⟩).outputs[" << i
          << "]!) = " << (name == "explicit_default" ? c.explicit_value : c.implicit_value) << " := by decide +kernel\n";
    }
  }
  ASSERT_TRUE(out.good());
}

TEST(DesignScan, HotmuxWithoutArmsIsRefused) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_hotmux_empty");
  auto io = lib.create_io("hotmux_empty");
  io->add_output("y", 1);
  io->set_bits("y", 8);
  auto g = io->create_graph();
  auto node = create_typed_node(*g, Ntype_op::Hotmux);
  set_bits(node.create_driver_pin(0), 8);
  // A lone pid 0 is a trailing default with no arm, which is not a multiplexor.
  livehd::graph_util::create_const(*g, *Dlop::create_integer(7)).connect_sink(node.create_sink_pin(0));
  node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  EXPECT_THROW(scan_design(*g, {}), std::runtime_error);
}

// The node-width ceiling is OPT-IN. Scanning with default options must accept a
// node of any finite width LiveHD can represent; only an explicitly requested
// `max_width` may refuse one. A default ceiling here refuses designs the rest of
// the tool handles perfectly well -- rows B09 and B10 of the 12x5 matrix carry
// 3536- and 2080-bit nodes and were turned away by a 1024 default nobody asked
// for, which read as "the emitter cannot do this design" when it could.
TEST(DesignScan, WideNodesScanByDefaultAndOnlyAnExplicitCapRefusesThem) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_wide_node");
  auto io = lib.create_io("wide_node");
  io->add_input("a", 1);
  io->set_bits("a", 3536);
  io->add_input("b", 2);
  io->set_bits("b", 3536);
  io->add_output("y", 1);
  io->set_bits("y", 3536);
  auto g = io->create_graph();
  auto node = create_typed_node(*g, Ntype_op::And);
  set_bits(node.create_driver_pin(0), 3536);
  g->get_input_pin("a").connect_sink(node.create_sink_pin(0));
  g->get_input_pin("b").connect_sink(node.create_sink_pin(1));
  node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));

  EXPECT_NO_THROW(scan_design(*g, {})) << "the default must impose no width cap";
  EXPECT_THROW(scan_design(*g, ScanOptions{.max_width = 1024}), std::runtime_error) << "an explicitly requested cap must still refuse a node above it";
}

// Same property through the Get_mask path, which infers a width rather than
// reading one off a pin. `[0:1025]` is a well-formed 1026-bit extraction: it
// satisfies `0 <= lo < hi`, and a mask wider than its source extends rather
// than being malformed. Only an explicit cap may turn it away.
TEST(DesignScan, WideMaskEndpointsScanByDefaultAndOnlyAnExplicitCapRefusesThem) {
  using namespace livehd::graph_util;
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_wide_mask");
  auto io = lib.create_io("wide_mask");
  io->add_output("y", 1);
  io->set_bits("y", 8);
  auto g = io->create_graph();
  auto node = create_typed_node(*g, Ntype_op::Get_mask);
  const auto drive = [&](std::string_view name, int value) { create_const(*g, *Dlop::create_integer(value)).connect_sink(setup_sink_by_name(node, name)); };
  drive("a", 171);
  drive("lo", 0);
  drive("hi", 1025);
  set_bits(node.create_driver_pin(0), 8);
  node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));

  EXPECT_NO_THROW(scan_design(*g, {})) << "a 1026-bit mask is well formed; the default imposes no cap";
  EXPECT_THROW(scan_design(*g, ScanOptions{.max_width = 1024}), std::runtime_error) << "an explicitly requested cap must still refuse it";
}

TEST(DesignScan, ConstantPoolPreservesUnsizedValuesAndSignedWidths) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_const_pool");
  auto io = lib.create_io("constant_pool");
  io->add_output("positive", 1);
  io->set_bits("positive", 32);
  io->add_output("negative", 2);
  io->set_bits("negative", 8);
  auto g = io->create_graph();
  livehd::graph_util::create_const(*g, *Dlop::create_integer(0x6000000)).connect_sink(g->get_output_pin("positive"));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(-64)).connect_sink(g->get_output_pin("negative"));
  const auto design = scan_design(*g, {});
  ASSERT_EQ(design.outputs.size(), 2);
  ASSERT_TRUE(design.outputs[0].driver.has_value());
  ASSERT_TRUE(design.outputs[1].driver.has_value());
  EXPECT_EQ(design.outputs[0].driver->value, "-64");
  EXPECT_EQ(design.outputs[0].driver->intrinsic_width, 7);
  EXPECT_EQ(design.outputs[1].driver->value, "100663296");
  EXPECT_EQ(design.outputs[1].driver->intrinsic_width, 27);
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.sources.size(), 2);
  EXPECT_EQ(cert.sources[0].const_int, "-64");
  EXPECT_EQ(cert.sources[0].width, 8);
  EXPECT_EQ(cert.sources[1].const_int, "100663296");
  EXPECT_EQ(cert.sources[1].width, 32);
}
TEST(DesignScan, EndpointMasksPreserveExtractionAndReplacement) {
  using namespace livehd::graph_util;
  // Include a window crossing bit 64 and a window above the source width.
  for (const auto& [lo, hi, width] : std::vector<std::tuple<int, int, int>>{
           { 0,  8,  8},
           { 3,  6,  8},
           { 7,  8,  8},
           { 8, 12,  8},
           {63, 67, 80}
  }) {
    for (const auto op : {Ntype_op::Get_mask, Ntype_op::Set_mask}) {
      const bool get = op == Ntype_op::Get_mask;
      const auto name = std::string(get ? "get_window_" : "set_window_") + std::to_string(lo) + "_" + std::to_string(hi);
      auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_" + name);
      auto io = lib.create_io(name);
      io->add_input("a", 1);
      io->set_bits("a", width);
      io->add_input("v", 2);
      io->set_bits("v", width);
      io->add_output("y", 1);
      io->set_bits("y", get ? hi - lo : width);
      auto g = io->create_graph();
      for (const auto& decl : io->get_input_pin_decls()) {
        set_bits(g->get_input_pin(decl.name), bits_of(g->get_input_pin(decl.name), *io, decl.name));
      }
      auto node = create_typed_node(*g, op);
      connect_mask_operands(node, g->get_input_pin("a"), lo, hi, get ? hhds::Pin_class{} : g->get_input_pin("v"));
      set_bits(node.create_driver_pin(0), get ? hi - lo : width);
      node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
      const auto design = scan_design(*g, {});
      ASSERT_EQ(design.nodes.size(), 1);
      const auto& operands = design.nodes.front().operands;
      ASSERT_EQ(operands.size(), get ? 2 : 3);
      EXPECT_EQ(operands[1].driver.kind, PinKind::Constant);
      EXPECT_EQ(operands[1].driver.width, hi == 67 ? 68 : hi);
      EXPECT_EQ(operands[1].driver.value, mask_window_const(lo, hi).to_decimal_string());
      const auto cert = build_certificate(design, {});
      if (const char* dir = std::getenv("LHD_LEAN_MASK_ORACLES")) {
        std::ofstream out(std::string(dir) + "/" + name + ".lean");
        std::ostringstream emitted;
        emit_design_cert(design, cert, emitted);
        // SetMask remains an intentional verified-compiler refusal. Exercise
        // the certificate interpreter without claiming a compiled proof.
        const auto text = emitted.str();
        out << text.substr(0, text.find("/-- Compile-and-run."));
        // Use ordinary Nat arithmetic as the oracle, independently of both
        // the legacy emitter and the mask primitives used by DesignCert.
        out << "\nopen Compiler\n";
        out << "def inputs (a v : Nat) := #[mk_bv " << width << " (Int.ofNat a), mk_bv " << width << " (Int.ofNat v)]\n";
        out << "def expected (a v : Nat) : Nat := ";
        if (get) {
          out << "((a % 2^" << width << ") / 2^" << lo << ") % 2^" << hi - lo;
        } else {
          out << "((a % 2^" << lo << ") + ((v % 2^" << hi - lo << ") * 2^" << lo << ") + ((a / 2^" << hi << ") * 2^" << hi << ")) % 2^" << width;
        }
        out << "\nexample : ([0, 1, 15, 127, 128, 171, 255, 2^64 + 2^63 + 3] : List Nat).all (fun a => "
               "([0, 1, 3, 15, 255] : List Nat).all (fun v => "
               "bv_uint ((interpretDesign "
            << name << "_designCert (allEdges " << name
            << "_designCert) (inputs a v) ⟨#[], #[]⟩).outputs[0]!) == Int.ofNat (expected a v))) = true := by decide +kernel\n";
        ASSERT_TRUE(out.good());
      }
    }
  }
}
// The rule is `0 <= lo < hi` and nothing more (design_scan.cpp:1022). A mask
// WIDER than its source is legitimate -- it extends -- so do not add a wide
// endpoint pair here expecting a refusal: that is a `max_width` question, and
// it lives in WideNodesScanByDefaultAndOnlyAnExplicitCapRefusesThem below.
TEST(DesignScan, InvalidMaskEndpointsAreRefused) {
  using namespace livehd::graph_util;
  for (const auto& [lo, hi] : std::vector<std::pair<int, int>>{
           {-1, 3},
           { 3, 3},
           { 4, 3}
  }) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_bad_range_" + std::to_string(lo) + "_" + std::to_string(hi));
    auto io = lib.create_io("bad_range");
    io->add_output("y", 1);
    io->set_bits("y", 8);
    auto g = io->create_graph();
    auto node = create_typed_node(*g, Ntype_op::Get_mask);
    const auto drive = [&](std::string_view name, int value) { create_const(*g, *Dlop::create_integer(value)).connect_sink(setup_sink_by_name(node, name)); };
    drive("a", 171);
    drive("lo", lo);
    drive("hi", hi);
    set_bits(node.create_driver_pin(0), 8);
    node.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    EXPECT_THROW(scan_design(*g, {}), std::runtime_error);
  }
}
TEST(DesignScan, ConcatLowersDeclaredWindowsWithoutMutatingGraph) {
  using namespace livehd::graph_util;
  struct Case {
    const char* name;
    int a_bits, a_window;
    bool signed_a;
    int constant, constant_window, b_bits, b_window;
    int result_bits = 0;
  };
  for (const auto& c : std::vector<Case>{
           {"padding", 3, 8, false, 4, 8, 4, 4},
           {"signed", 3, 8, true, -1, 3, 4, 4},
           {"wide_signed", 8, 72, true, -64, 7, 1, 1},
           {"wide_unsigned", 8, 72, false, 4, 4, 4, 4},
           {"negative_constant", 1, 1, false, -1, 8, 3, 3},
           {"narrow_top", 3, 8, false, 4, 8, 4, 4, 15},
           {"narrow_wide_top", 8, 72, false, 4, 4, 4, 4, 16},
           {"wide_result", 3, 8, false, 4, 8, 4, 4, 24}
  }) {
    SCOPED_TRACE(c.name);
    const auto name = std::string("concat_") + c.name;
    const auto library_name = "lgdb_scan_" + name;
    auto& lib = livehd::Hhds_graph_library::instance(library_name);
    auto io = lib.create_io(name);
    io->add_input("a", 1);
    io->set_bits("a", c.a_bits);
    io->add_input("b", 2);
    io->set_bits("b", c.b_bits);
    const auto width = c.result_bits > 0 ? c.result_bits : c.a_window + c.constant_window + c.b_window;
    io->add_output("y", 1);
    io->set_bits("y", width);
    auto g = io->create_graph();
    const auto a = g->get_input_pin("a");
    const auto b = g->get_input_pin("b");
    set_bits(a, c.a_bits);
    set_bits(b, c.b_bits);
    if (c.signed_a) {
      set_sign(a);
    } else {
      set_unsign(a);
    }
    set_unsign(b);
    auto concat = create_typed_node(*g, Ntype_op::Concat);
    const auto drive_const = [&](int port, int value) { create_const(*g, *Dlop::create_integer(value)).connect_sink(concat.create_sink_pin(port)); };
    a.connect_sink(concat.create_sink_pin(0));
    drive_const(1, c.a_window);
    drive_const(2, c.constant);
    drive_const(3, c.constant_window);
    b.connect_sink(concat.create_sink_pin(4));
    drive_const(5, c.b_window);
    set_bits(concat.create_driver_pin(0), width);
    concat.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    size_t before = 0;
    for ([[maybe_unused]] const auto n : g->body().nodes()) {
      ++before;
    }
    const auto design = scan_design(*g, {});
    const auto cert = build_certificate(design, {});
    ASSERT_FALSE(design.nodes.empty());
    EXPECT_EQ(design.nodes.back().id, concat.get_debug_nid());
    EXPECT_EQ(design.nodes.back().op, ScanOp::Or);
    EXPECT_EQ(design.nodes.back().width, width);
    const auto lanes = concat_lanes(concat);
    ASSERT_EQ(lanes.size(), 3);
    EXPECT_EQ(lanes[0].offset, c.constant_window + c.b_window);
    EXPECT_EQ(lanes[1].offset, c.b_window);
    EXPECT_EQ(lanes[2].offset, 0);
    std::set<uint32_t> ids;
    for (const auto& n : design.nodes) {
      EXPECT_TRUE(n.op == ScanOp::Or || n.op == ScanOp::SHL || n.op == ScanOp::Sext);
      EXPECT_TRUE(ids.insert(n.id).second);
    }
    size_t after = 0;
    for ([[maybe_unused]] const auto n : g->body().nodes()) {
      ++after;
    }
    EXPECT_EQ(before, after);
    EXPECT_EQ(type_op_of(concat), Ntype_op::Concat);
    std::ostringstream first, second;
    emit_design_cert(design, cert, first);
    const auto again = scan_design(*g, {});
    emit_design_cert(again, build_certificate(again, {}), second);
    EXPECT_EQ(first.str(), second.str());
    if (const char* dir = std::getenv("LHD_LEAN_CONCAT_ORACLES")) {
      std::ofstream out(std::string(dir) + "/" + name + ".lean");
      out << first.str();
      out << "\ndef laneA (a : Nat) : Int :=\n  let v : Int := Int.ofNat (a % 2^" << c.a_bits << ")\n  (";
      if (c.signed_a) {
        out << "if v < 2^" << c.a_bits - 1 << " then v else v - 2^" << c.a_bits;
      } else {
        out << "v";
      }
      out << ") % 2^" << c.a_window << "\n";
      out << "def expected (a b : Nat) : Int := (laneA a * 2^" << c.constant_window + c.b_window << " + ((" << c.constant << " : Int) % 2^" << c.constant_window
          << ") * 2^" << c.b_window << " + Int.ofNat (b % 2^" << c.b_bits << ")) % 2^" << width << "\n";
      // Exhaust every input bit pattern, including negative signed lanes.
      // Wide outputs test sign extension and offsets across bit 64.
      out << "example : (List.range (2^" << c.a_bits << ")).all (fun a => (List.range (2^" << c.b_bits << ")).all (fun b => bv_uint ((interpretDesign " << name
          << "_designCert (allEdges " << name << "_designCert) #[mk_bv " << c.a_bits << " (Int.ofNat a), mk_bv " << c.b_bits
          << " (Int.ofNat b)] ⟨#[], #[]⟩).outputs[0]!) == expected a b)) = true := by decide +kernel\n";
      ASSERT_TRUE(out.good());
      std::filesystem::create_directories(library_name);
      livehd::Hhds_graph_library::save(library_name);
    }
  }
}
TEST(DesignScan, MalformedConcatIsRefused) {
  using namespace livehd::graph_util;
  for (int kind = 0; kind != 6; ++kind) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_bad_concat_" + std::to_string(kind));
    auto io = lib.create_io("bad_concat");
    io->add_input("a", 1);
    io->set_bits("a", 8);
    io->add_output("y", 1);
    io->set_bits("y", kind == 4 ? 4 : 8);
    auto g = io->create_graph();
    set_bits(g->get_input_pin("a"), 8);
    auto concat = create_typed_node(*g, Ntype_op::Concat);
    g->get_input_pin("a").connect_sink(concat.create_sink_pin(0));
    if (kind == 0) {
      g->get_input_pin("a").connect_sink(concat.create_sink_pin(1));
    } else if (kind != 1) {
      const auto lane_width = kind == 2 ? 0 : kind == 3 ? -1 : kind == 4 ? 4 : 7;
      create_const(*g, *Dlop::create_integer(lane_width)).connect_sink(concat.create_sink_pin(kind == 5 ? 3 : 1));
    }
    set_bits(concat.create_driver_pin(0), kind == 4 ? 4 : 8);
    concat.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
    EXPECT_THROW(scan_design(*g, {}), std::runtime_error);
  }
}

TEST(DesignScan, SynchronousRomRetainsContentsAndEnable) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_rom");
  auto io = lib.create_io("sync_rom");
  io->add_input("address", 1);
  io->set_bits("address", 2);
  io->add_input("enable", 2);
  io->set_bits("enable", 1);
  io->add_output("data", 1);
  io->set_bits("data", 8);
  auto g = io->create_graph();
  auto memory = create_proven_memory(*g);
  set_bits(memory.create_driver_pin(0), 8);
  auto policy = [&](std::string_view name, int64_t value) {
    auto pin = livehd::graph_util::create_const(*g, *Dlop::create_integer(value));
    pin.connect_sink(memory.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name)));
  };
  policy("bits", 8);
  policy("size", 3);
  policy("type", 1);
  policy("rdport", 1);
  policy("initial", 0x030201);
  g->get_input_pin("address").connect_sink(memory.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "addr")));
  g->get_input_pin("enable").connect_sink(memory.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "enable")));
  memory.create_driver_pin(0).connect_sink(g->get_output_pin("data"));
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.flops.size(), 1);
  EXPECT_TRUE(cert.memories.empty());
  EXPECT_EQ(cert.sources[0].rom_contents, (std::vector<std::string>{"1", "2", "3"}));
  EXPECT_EQ(cert.nodes.back().op.kind, Operation::MuxBool);
}

Memory_info_result preload_rom_entries(std::string_view lgdb, int64_t bits, int64_t size, const std::string& hex) {
  const auto dir = std::filesystem::path(LIVEHD_TEST_RUNTIME_DIR) / "preload" / lgdb;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  const auto file = std::filesystem::absolute(dir / "rom.hex");
  std::ofstream(file) << hex;
  auto& lib = livehd::Hhds_graph_library::instance(std::string(lgdb));
  auto io = lib.create_io("preload_rom");
  int address_bits = 1;
  while ((int64_t{1} << address_bits) < size) {
    ++address_bits;
  }
  io->add_input("address", 1);
  io->set_bits("address", address_bits);
  io->add_input("enable", 2);
  io->set_bits("enable", 1);
  io->add_output("data", 1);
  io->set_bits("data", static_cast<int>(bits));
  auto g = io->create_graph();
  auto memory = create_proven_memory(*g);
  set_bits(memory.create_driver_pin(0), static_cast<int>(bits));
  auto sink = [&](std::string_view name) { return memory.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name)); };
  auto policy = [&](std::string_view name, int64_t value) { livehd::graph_util::create_const(*g, *Dlop::create_integer(value)).connect_sink(sink(name)); };
  policy("bits", bits);
  policy("size", size);
  policy("type", 1);
  policy("rdport", 1);
  livehd::graph_util::create_const(*g, *Dlop::create_string("@readmemh:1:" + file.string())).connect_sink(sink("initial"));
  g->get_input_pin("address").connect_sink(sink("addr"));
  g->get_input_pin("enable").connect_sink(sink("enable"));
  memory.create_driver_pin(0).connect_sink(g->get_output_pin("data"));
  lean_pass::LeanCtx ctx;
  ctx.g = &*g;
  const auto info = lean_pass::parse_memory_info(ctx, memory);
  return {info.is_rom, info.rom_contents};
}

TEST(DesignScanMemoryPreload, EntriesComeFromTheFileWordsPastOneDlop) {
  constexpr int64_t size = int64_t{1} << 16;
  const auto got = preload_rom_entries("lgdb_scan_preload_wide", 32, size, "00000001\n00000002\n@8000\n0000dead\n@8000\n0000beef\n@ffff\ncafef00d\n");
  EXPECT_TRUE(got.is_rom);
  ASSERT_EQ(got.entries.size(), static_cast<size_t>(size));
  EXPECT_EQ(got.entries[0], "1");
  EXPECT_EQ(got.entries[1], "2");
  EXPECT_EQ(got.entries[0x8000], std::to_string(0xbeef)) << "a later word for one address replaces an earlier one";
  EXPECT_EQ(got.entries[0xffff], std::to_string(0xcafef00dU)) << "the last entry is the file's";
  EXPECT_EQ(std::count(got.entries.begin(), got.entries.end(), "0"), size - 4) << "every entry the file does not name is 0";
}

TEST(DesignScanMemoryPreload, SmallFileEqualsLiteralInitializer) {
  const auto got = preload_rom_entries("lgdb_scan_preload_small", 8, 3, "01\n02\n03\n");
  EXPECT_TRUE(got.is_rom);
  EXPECT_EQ(got.entries, (std::vector<std::string>{"1", "2", "3"})) << "SynchronousRomRetainsContentsAndEnable's literal 0x030201";
}

// The same ROM WITHOUT pass.bitwidth's address proof (what `--set
// sim.debug=true` leaves): no certificate is written, and the refusal says why.
TEST(DesignScan, UnprovenMemoryIsRefused) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_unproven");
  auto io = lib.create_io("unproven_rom");
  io->add_input("address", 1);
  io->set_bits("address", 2);
  io->add_input("enable", 2);
  io->set_bits("enable", 1);
  io->add_output("data", 1);
  io->set_bits("data", 8);
  auto g = io->create_graph();
  auto memory = create_typed_node(*g, Ntype_op::Memory);
  set_bits(memory.create_driver_pin(0), 8);
  auto policy = [&](std::string_view name, int64_t value) {
    auto pin = livehd::graph_util::create_const(*g, *Dlop::create_integer(value));
    pin.connect_sink(memory.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name)));
  };
  policy("bits", 8);
  policy("size", 3);
  policy("type", 1);
  policy("rdport", 1);
  policy("initial", 0x030201);
  g->get_input_pin("address").connect_sink(memory.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "addr")));
  g->get_input_pin("enable").connect_sink(memory.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "enable")));
  memory.create_driver_pin(0).connect_sink(g->get_output_pin("data"));
  try {
    const auto design = scan_design(*g, {});
    (void)build_certificate(design, {});
    FAIL() << "a memory pass.bitwidth did not prove was exported";
  } catch (const std::exception& e) {
    EXPECT_NE(std::string(e.what()).find("pass.bitwidth did not prove every port address inside [0, size)"), std::string::npos) << e.what();
  }
}

// THE EXPORTER'S MEMORY DEPTH (case C11 of the format test plan).
//
// A Memory cell's `size` is the memory's real depth, DCERT4's `MemoryDesc.depth`: its address
// width is ceil_log2(size), so a size that is not a power of two leaves words in the 2^aw table
// that the hardware does not have, and the Lean loader refuses any access that could reach them
// (`Compiler.MemAddr`). memory_lowering copies the size into the certificate; until these tests,
// only the self-tests that need a built lhd checked it. A RAM of `size` words, one write port and
// one synchronous read port on one clock, 4-bit addresses.
std::shared_ptr<hhds::Graph> build_depth_fixture(std::string_view lgdb, int64_t size) {
  auto& lib = livehd::Hhds_graph_library::instance(std::string(lgdb));
  auto io = lib.create_io("depthfix");
  uint32_t pid = 1;
  for (const char* n : {"clk", "we", "re"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 1);
  }
  for (const char* n : {"waddr", "raddr"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 4);
  }
  io->add_input("wdata", pid++);
  io->set_bits("wdata", 8);
  io->add_output("rdata", 1);
  io->set_bits("rdata", 8);
  auto g = io->create_graph();
  auto ram = create_proven_memory(*g);
  // the read port's data: pin (#write ports + read ordinal) = 1
  set_bits(ram.create_driver_pin(1), 8);
  const auto mstride = static_cast<uint32_t>(Ntype::Memory_port_stride);
  auto sink = [&](std::string_view n, uint32_t port) { return ram.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + port * mstride); };
  auto cst
      = [&](std::string_view n, int64_t v, uint32_t port = 0) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(sink(n, port)); };
  cst("bits", 8);
  cst("size", size);
  cst("type", 1);  // synchronous read
  cst("wensize", 1);
  cst("fwd", 0);
  cst("posclk", 1);
  cst("rdport", 0, 0);  // port 0 writes
  cst("rdport", 1, 1);  // port 1 reads
  g->get_input_pin("waddr").connect_sink(sink("addr", 0));
  g->get_input_pin("wdata").connect_sink(sink("din", 0));
  g->get_input_pin("we").connect_sink(sink("enable", 0));
  g->get_input_pin("raddr").connect_sink(sink("addr", 1));
  g->get_input_pin("re").connect_sink(sink("enable", 1));
  g->get_input_pin("clk").connect_sink(sink("clock_pin", 0));
  g->get_input_pin("clk").connect_sink(sink("clock_pin", 1));
  ram.create_driver_pin(1).connect_sink(g->get_output_pin("rdata"));
  return g;
}

// The records of section `k` of a DCERT4 text (0 sources, 1 nodes, 2 outputs, 3 flops,
// 4 memories, 5 clocks): each section is its count, then one record a line (no clock name here
// holds a newline).
std::vector<std::string> dcert_section(const std::string& text, size_t k) {
  std::istringstream in(text);
  std::string line;
  std::vector<std::string> recs;
  std::getline(in, line);  // the magic
  for (size_t s = 0; s <= k; ++s) {
    if (!std::getline(in, line)) {
      ADD_FAILURE() << "the certificate ends before section " << s;
      return {};
    }
    const auto n = std::stoul(line);
    recs.clear();
    for (size_t r = 0; r < n && std::getline(in, line); ++r) {
      recs.push_back(line);
    }
  }
  return recs;
}

TEST(DesignScanMemoryDepth, PartialTableCarriesItsDepth) {
  auto g = build_depth_fixture("lgdb_depth_12", 12);
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.memories.size(), 1u);
  EXPECT_EQ(cert.memories[0].addr_w, 4u) << "12 words need a 4-bit address";
  EXPECT_EQ(cert.memories[0].depth, 12u) << "the cell's size is the memory's depth";
  const auto text = render_dcert(cert);
  ASSERT_EQ(text.rfind("DCERT4\n", 0), 0u) << "the certificate is not DCERT4";
  const auto mems = dcert_section(text, 4);
  ASSERT_EQ(mems.size(), 1u);
  EXPECT_TRUE(mems[0].starts_with("4 8 ")) << "aw 4, dw 8: " << mems[0];
  EXPECT_TRUE(mems[0].ends_with(" 12")) << "the memory record's last field is its depth: " << mems[0];
  std::ostringstream literal;
  emit_design_cert(design, cert, literal);
  EXPECT_NE(literal.str().find("depth := 12 }"), std::string::npos) << literal.str();
}

TEST(DesignScanMemoryDepth, WholeTableCarriesItsDepth) {
  auto g = build_depth_fixture("lgdb_depth_16", 16);
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.memories.size(), 1u);
  EXPECT_EQ(cert.memories[0].addr_w, 4u);
  EXPECT_EQ(cert.memories[0].depth, 16u);
  const auto mems = dcert_section(render_dcert(cert), 4);
  ASSERT_EQ(mems.size(), 1u);
  EXPECT_TRUE(mems[0].ends_with(" 16")) << mems[0];
  // the literal states a depth only for a partial table: `depth` defaults to 2 ^ aw
  std::ostringstream literal;
  emit_design_cert(design, cert, literal);
  EXPECT_EQ(literal.str().find("depth :="), std::string::npos) << literal.str();
}

// Unset (0) is the whole 2^aw table, which a 64-bit address cannot name: the DCERT4 writer
// refuses such a memory rather than writing a depth it would have to guess.
TEST(DesignScanMemoryDepth, AnUnsetDepthIsTheWholeTableOrRefused) {
  auto g = build_depth_fixture("lgdb_depth_unset", 12);
  auto cert = build_certificate(scan_design(*g, {}), {});
  ASSERT_EQ(cert.memories.size(), 1u);
  cert.memories[0].depth = 0;
  const auto mems = dcert_section(render_dcert(cert), 4);
  ASSERT_EQ(mems.size(), 1u);
  EXPECT_TRUE(mems[0].ends_with(" 16")) << "an unset depth is the whole table: " << mems[0];
  cert.memories[0].addr_w = 64;
  EXPECT_THROW(render_dcert(cert), std::invalid_argument);
}

// Three transparent wrappers may sit between a primary input and an
// asynchronous reset pin: the emitter's arity-1 Or resize, a zero-based
// Get_mask window covering the source, and a ONE-BIT Sext. The last is what
// CVA6's controller and CORE-ET's CSR blocks actually emit; without it those
// flops are refused as "not driven by a primary input".
TEST(DesignScan, ActiveLowAsyncResetSurvivesResizingAndControlsNextState) {
  enum Wrapper { kOr, kEndpoint, kSext };
  for (const int wrapper : {kOr, kEndpoint, kSext}) {
    const bool endpoint_resize = wrapper == kEndpoint;
    auto& lib
        = livehd::Hhds_graph_library::instance(wrapper == kOr ? "lgdb_scan_reset" : (endpoint_resize ? "lgdb_scan_reset_endpoint" : "lgdb_scan_reset_sext"));
    auto io = lib.create_io("reset_fixture");
    io->add_input("clk", 1);
    io->set_bits("clk", 1);
    io->add_input("enable", 2);
    io->set_bits("enable", 1);
    io->add_input("rst", 3);
    io->set_bits("rst", 1);
    io->add_output("q", 1);
    io->set_bits("q", 8);
    auto g = io->create_graph();
    auto flop = create_typed_node(*g, Ntype_op::Flop);
    set_bits(flop.create_driver_pin(0), 8);
    auto resize = create_typed_node(*g, endpoint_resize ? Ntype_op::Get_mask : (wrapper == kSext ? Ntype_op::Sext : Ntype_op::Or));
    set_bits(resize.create_driver_pin(0), 1);
    if (endpoint_resize) {
      set_bits(g->get_input_pin("rst"), 1);
      livehd::graph_util::connect_mask_operands(resize, g->get_input_pin("rst"), 0, 1);
    } else if (wrapper == kSext) {
      // Sext(a, b): keep the low b bits of a and sign-extend from bit b-1.
      // The transparency rule reads the SOURCE PIN's width, which is populated
      // by set_bits on the pin and not by the io declaration alone -- the
      // endpoint branch above needs the same call for the same reason.
      set_bits(g->get_input_pin("rst"), 1);
      g->get_input_pin("rst").connect_sink(livehd::graph_util::setup_sink_by_name(resize, "a"));
      livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(livehd::graph_util::setup_sink_by_name(resize, "b"));
    } else {
      g->get_input_pin("rst").connect_sink(resize.create_sink_pin(0));
    }
    resize.create_driver_pin(0).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "reset_pin")));
    g->get_input_pin("enable").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "enable")));
    g->get_input_pin("clk").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
    auto drive = [&](std::string_view name, int64_t value) {
      livehd::graph_util::create_const(*g, *Dlop::create_integer(value)).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, name)));
    };
    drive("din", 12);
    drive("initial", 7);
    drive("async", 1);
    drive("negreset", 1);
    flop.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
    const auto design = scan_design(*g, {});
    ASSERT_EQ(design.flops.size(), 1);
    EXPECT_TRUE(design.flops[0].active_low);
    EXPECT_EQ(design.flops[0].reset_input, design.inputs[2].id);
    const auto cert = build_certificate(design, {});
    ASSERT_EQ(cert.flops.size(), 1);
    EXPECT_TRUE(cert.flops[0].reset_active_low);
    EXPECT_TRUE(cert.sources[0].async_reset);
    EXPECT_TRUE(cert.sources[0].reset_active_low);
    // Optional end-to-end Lean oracle, always written under the caller's project
    // runtime directory. Run this test with LHD_LEAN_RESET_FIXTURE=<path>.lean, then
    // elaborate that file with the compiler library on LEAN_PATH.
    if (const char* path = std::getenv("LHD_LEAN_RESET_FIXTURE")) {
      std::ofstream out(path);
      emit_design_cert(design, cert, out);
      out << R"(
def reset_fixture_initial : RuntimeState := ⟨#[mk_bv 8 5], #[]⟩
-- rst=0 asserts reset, even with enable=0: both Q and the next state are 7.
example : bv_uint ((reset_fixture_step #[mk_bv 1 0, mk_bv 1 0, mk_bv 1 0]
    reset_fixture_initial).outputs[0]!) = 7 := by decide +kernel
example : bv_uint ((reset_fixture_step #[mk_bv 1 0, mk_bv 1 0, mk_bv 1 0]
    reset_fixture_initial).nextState.flops[0]!) = 7 := by decide +kernel
-- rst=1 releases reset. Disabled state holds 5; enabled state takes din=12.
example : bv_uint ((reset_fixture_step #[mk_bv 1 0, mk_bv 1 0, mk_bv 1 1]
    reset_fixture_initial).nextState.flops[0]!) = 5 := by decide +kernel
example : bv_uint ((reset_fixture_step #[mk_bv 1 0, mk_bv 1 1, mk_bv 1 1]
    reset_fixture_initial).nextState.flops[0]!) = 12 := by decide +kernel
)";
      ASSERT_TRUE(out.good());
    }
  }
}

// The Sext wrapper is transparent to a CONDITION only for a ONE-BIT source with
// a constant amount of at least one. Every other shape must keep refusing:
// Sext(a, b) truncates to the low b bits BEFORE sign-extending, so for a wider
// source `nonzero(Sext(a,b))` asks about those low bits rather than about `a`,
// and following it would silently change which condition resets the flop.
//
// This is the "do not loosen the primary-input reset restriction" half of the
// repair. Without it the positive case above could be satisfied by a rule that
// follows any Sext at all.
//
// Such a reset is a combinational function of primary inputs
// and lowers through an override node whose selector is the Sext ITSELF, so
// the condition is exact. What must still never happen is the shortcut this
// test guards: resolving to the raw input (a `flopQAsync` reading `rst`).
TEST(DesignScan, NonTransparentSextResetWrapperIsStillRefused) {
  struct Shape {
    const char* name;
    uint32_t source_bits;
    int64_t amount;
    bool constant_amount;
  };
  for (const auto& shape : {
           Shape{   "wide_source", 4, 1,  true},
           Shape{   "zero_amount", 1, 0,  true},
           Shape{"dynamic_amount", 1, 1, false}
  }) {
    auto& lib = livehd::Hhds_graph_library::instance(std::string("lgdb_scan_reset_bad_") + shape.name);
    auto io = lib.create_io("reset_bad");
    io->add_input("clk", 1);
    io->set_bits("clk", 1);
    io->add_input("rst", 2);
    io->set_bits("rst", shape.source_bits);
    io->add_input("clk_unused", 4);
    io->set_bits("clk_unused", 1);
    io->add_input("amt", 3);
    io->set_bits("amt", 4);
    io->add_output("q", 1);
    io->set_bits("q", 8);
    auto g = io->create_graph();
    auto flop = create_typed_node(*g, Ntype_op::Flop);
    set_bits(flop.create_driver_pin(0), 8);
    auto sext = create_typed_node(*g, Ntype_op::Sext);
    set_bits(sext.create_driver_pin(0), 1);
    set_bits(g->get_input_pin("rst"), shape.source_bits);
    g->get_input_pin("rst").connect_sink(livehd::graph_util::setup_sink_by_name(sext, "a"));
    if (shape.constant_amount) {
      livehd::graph_util::create_const(*g, *Dlop::create_integer(shape.amount)).connect_sink(livehd::graph_util::setup_sink_by_name(sext, "b"));
    } else {
      g->get_input_pin("amt").connect_sink(livehd::graph_util::setup_sink_by_name(sext, "b"));
    }
    sext.create_driver_pin(0).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "reset_pin")));
    g->get_input_pin("clk").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
    auto drive = [&](std::string_view name, int64_t value) {
      livehd::graph_util::create_const(*g, *Dlop::create_integer(value)).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, name)));
    };
    drive("din", 12);
    drive("async", 1);
    flop.create_driver_pin(0).connect_sink(g->get_output_pin("q"));

    const auto design = scan_design(*g, {});
    ASSERT_EQ(design.flops.size(), 1u) << shape.name;
    EXPECT_FALSE(design.flops[0].reset_input.has_value()) << shape.name << ": a non-transparent Sext must not resolve to a primary input";
    const auto c = build_certificate(design, {});
    for (const auto& src : c.sources) {
      EXPECT_FALSE(src.async_reset) << shape.name << ": no source may read the raw input as the reset";
    }
    ASSERT_EQ(c.flops.size(), 1u) << shape.name;
    ASSERT_TRUE(c.flops[0].reset_pin.has_value()) << shape.name;
    bool overridden = false;
    for (const auto& n : c.nodes) {
      if (n.op.kind == Operation::MuxBool && !n.deps.empty() && n.deps[0] == *c.flops[0].reset_pin) {
        overridden = true;
      }
    }
    EXPECT_TRUE(overridden) << shape.name << ": the read side must select on the Sext's own slot";
  }
}

TEST(DesignScan, RejectsCombinationalCycleAndZeroWidth) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_cycle");
  auto io = lib.create_io("cycle");
  io->add_output("y", 1);
  io->set_bits("y", 1);
  auto g = io->create_graph();
  auto a = create_typed_node(*g, Ntype_op::Not);
  auto b = create_typed_node(*g, Ntype_op::Not);
  set_bits(a.create_driver_pin(0), 1);
  set_bits(b.create_driver_pin(0), 1);
  a.create_driver_pin(0).connect_sink(b.create_sink_pin(0));
  b.create_driver_pin(0).connect_sink(a.create_sink_pin(0));
  a.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  EXPECT_THROW(scan_design(*g, {}), std::runtime_error);
  auto empty_io = lib.create_io("zero");
  empty_io->add_input("x", 0);
  auto empty = empty_io->create_graph();
  EXPECT_THROW(scan_design(*empty, {}), std::runtime_error);
}

// ---------------------------------------------------------------------------
// Clock-domain resolution (MASTER_INTEGRATION.md R13.3, step 2).
//
// Every test here is about a REFUSAL or an ORDINAL, because those are the two
// ways domain resolution goes wrong silently. A refusal that does not happen
// ships a design whose timing nobody checked; an ordinal that merges two roots
// makes two time bases commit together forever after. Neither surfaces as a
// proof failure -- a certificate proves whatever it was given.
// ---------------------------------------------------------------------------

// `clock_of[i]` names the input flop i clocks on; "" leaves it implicit.
struct ClockFixture {
  std::shared_ptr<hhds::Graph> g;
};

ClockFixture build_flops(std::string_view lgdb, const std::vector<std::string>& clock_of, const std::vector<uint32_t>& clock_bits = {}) {
  auto& lib = livehd::Hhds_graph_library::instance(std::string(lgdb));
  auto io = lib.create_io("clockfix");
  uint32_t pid = 1;
  std::set<std::string> added;
  for (size_t i = 0; i < clock_of.size(); ++i) {
    if (clock_of[i].empty() || added.count(clock_of[i])) {
      continue;
    }
    io->add_input(clock_of[i], pid++);
    io->set_bits(clock_of[i], clock_bits.empty() ? 1 : clock_bits[i]);
    added.insert(clock_of[i]);
  }
  io->add_input("d", pid++);
  io->set_bits("d", 8);
  for (size_t i = 0; i < clock_of.size(); ++i) {
    io->add_output("q" + std::to_string(i), static_cast<uint32_t>(i + 1));
    io->set_bits("q" + std::to_string(i), 8);
  }
  ClockFixture f;
  f.g = io->create_graph();
  for (size_t i = 0; i < clock_of.size(); ++i) {
    auto flop = create_typed_node(*f.g, Ntype_op::Flop);
    set_bits(flop.create_driver_pin(0), 8);
    f.g->get_input_pin("d").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")));
    if (!clock_of[i].empty()) {
      f.g->get_input_pin(clock_of[i]).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
    }
    flop.create_driver_pin(0).connect_sink(f.g->get_output_pin("q" + std::to_string(i)));
  }
  return f;
}

// Expect a refusal whose message explains itself. A refusal nobody can act on
// is only marginally better than no refusal.
void expect_refusal(hhds::Graph& g, std::string_view needle) {
  try {
    scan_design(g, {});
    ADD_FAILURE() << "expected a refusal mentioning: " << needle;
  } catch (const std::exception& e) {
    EXPECT_NE(std::string(e.what()).find(std::string(needle)), std::string::npos) << "refused, but not for the expected reason: " << e.what();
  }
}

// INDEPENDENT clocks get DISTINCT ordinals. Merging them is the failure that
// cannot be seen downstream: both flops would commit on every edge of one net
// and the certificate would prove exactly that.
TEST(DesignScanClocks, IndependentClocksGetDistinctOrdinals) {
  auto f = build_flops("lgdb_clk_independent", {"clk_a", "clk_b"});
  const auto design = scan_design(*f.g, {});
  ASSERT_EQ(design.flops.size(), 2u);
  EXPECT_EQ(design.clocks.size(), 2u);
  EXPECT_NE(design.flops[0].clock_ordinal, design.flops[1].clock_ordinal);
  // Both ordinals IN RANGE -- this is the `_clock_bounds` obligation the
  // emitted certificate has to discharge.
  for (const auto& fl : design.flops) {
    EXPECT_LT(fl.clock_ordinal, design.clocks.size());
  }
}

// Two flops on the SAME net share ONE ordinal. The converse failure: a resolver
// that gave every flop its own domain would quietly stop any two flops from
// ever committing in the same step.
TEST(DesignScanClocks, SameClockSharesOneOrdinal) {
  auto f = build_flops("lgdb_clk_shared", {"clk", "clk"});
  const auto design = scan_design(*f.g, {});
  ASSERT_EQ(design.flops.size(), 2u);
  EXPECT_EQ(design.clocks.size(), 1u);
  EXPECT_EQ(design.flops[0].clock_ordinal, design.flops[1].clock_ordinal);
}

// Ordinals are a function of the DESIGN, not of traversal order: two scans must
// number the domains identically or a certificate diff means nothing.
TEST(DesignScanClocks, OrdinalAssignmentIsDeterministicAndSorted) {
  auto f1 = build_flops("lgdb_clk_det1", {"clk_z", "clk_a", "clk_m"});
  auto f2 = build_flops("lgdb_clk_det2", {"clk_z", "clk_a", "clk_m"});
  const auto a = scan_design(*f1.g, {});
  const auto b = scan_design(*f2.g, {});
  ASSERT_EQ(a.clocks.size(), 3u);
  ASSERT_EQ(a.clocks.size(), b.clocks.size());
  for (size_t i = 0; i < a.clocks.size(); ++i) {
    EXPECT_EQ(a.clocks[i].key, b.clocks[i].key) << "domain " << i << " differs between two scans";
  }
  for (size_t i = 1; i < a.clocks.size(); ++i) {
    EXPECT_LT(a.clocks[i - 1].key, a.clocks[i].key) << "table is not sorted by structural key";
  }
}

// An IMPLICITLY clocked flop is a real domain, not an unresolvable cone -- it is
// the single most common state element in the tree.
TEST(DesignScanClocks, ImplicitClockIsADomain) {
  auto f = build_flops("lgdb_clk_implicit", {""});
  const auto design = scan_design(*f.g, {});
  ASSERT_EQ(design.flops.size(), 1u);
  ASSERT_EQ(design.clocks.size(), 1u);
  EXPECT_TRUE(design.clocks[0].implicit);
  EXPECT_EQ(design.flops[0].clock_ordinal, 0u);
}

// A MULTI-BIT clock root is REFUSED, not merged. `control_root` follows every
// Get_mask to the whole input, so `clks[0]` and `clks[1]` share one key and
// would otherwise land in one ordinal -- two time bases in one domain.
TEST(DesignScanClocks, MultiBitClockRootIsRefused) {
  auto f = build_flops("lgdb_clk_bus", {"clks"}, {4});
  expect_refusal(*f.g, "cannot be discriminated");
}

// A CONSTANT clock is refused. `commit_class_of` is not a refusal oracle here:
// the cone walk behind it stops at a constant and returns the CONSTANT as the
// net, so a flop clocked by a literal comes back with a well-formed commit
// class and would be accepted as an ordinary domain.
TEST(DesignScanClocks, ConstantClockIsRefused) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_const");
  auto io = lib.create_io("constclk");
  io->add_input("d", 1);
  io->set_bits("d", 8);
  io->add_output("q", 1);
  io->set_bits("q", 8);
  auto g = io->create_graph();
  auto flop = create_typed_node(*g, Ntype_op::Flop);
  set_bits(flop.create_driver_pin(0), 8);
  g->get_input_pin("d").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
  flop.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
  expect_refusal(*g, "CONSTANT");
}

// An Fflop with only `din` and `clock_pin` driven. `is_type_flop` counts it as
// a flop and the pin walk refuses only a DRIVEN `valid`/`stop`, so before the
// explicit refusal it was exported as a plain Flop with its handshake dropped.
TEST(DesignScanClocks, FflopIsRefusedByName) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_fflop");
  auto io = lib.create_io("fflop");
  io->add_input("clk", 1);
  io->set_bits("clk", 1);
  io->add_input("d", 2);
  io->set_bits("d", 8);
  io->add_output("q", 1);
  io->set_bits("q", 8);
  auto g = io->create_graph();
  auto ff = create_typed_node(*g, Ntype_op::Fflop);
  set_bits(ff.create_driver_pin(0), 8);
  g->get_input_pin("d").connect_sink(ff.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Fflop, "din")));
  g->get_input_pin("clk").connect_sink(ff.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Fflop, "clock_pin")));
  ff.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
  expect_refusal(*g, "is an Fflop");
}

namespace {
// A flop clocked through a Clock_cell(clk_ref = clk, en = <en_input or none>),
// the cell a Pyrope `Clock(clock_pin=, enable=)` lowers to.
std::shared_ptr<hhds::Graph> build_clock_cell_flop(std::string_view lgdb, bool with_enable) {
  auto& lib = livehd::Hhds_graph_library::instance(lgdb);
  auto io = lib.create_io("ccflop");
  io->add_input("clk", 1);
  io->set_bits("clk", 1);
  io->add_input("en", 2);
  io->set_bits("en", 1);
  io->add_input("d", 3);
  io->set_bits("d", 8);
  io->add_output("q", 1);
  io->set_bits("q", 8);
  auto g = io->create_graph();
  auto cell = create_typed_node(*g, Ntype_op::Clock_cell);
  set_bits(cell.create_driver_pin(0), 1);
  g->get_input_pin("clk").connect_sink(cell.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Clock_cell, "clk_ref")));
  if (with_enable) {
    g->get_input_pin("en").connect_sink(cell.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Clock_cell, "en")));
  }
  auto flop = create_typed_node(*g, Ntype_op::Flop);
  set_bits(flop.create_driver_pin(0), 8);
  g->get_input_pin("d").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")));
  cell.create_driver_pin(0).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
  flop.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
  return g;
}
}  // namespace

// A flop behind a Clock_cell GATE. `resolve_icg` walks through the cell to its
// reference clock, so the old check passed it and the commit class dropped the
// enable: the certificate loaded the flop while the gate was closed (measured on
// inou/prp/tests/sim/chained_clock_gates.prp, 2 of 6 periods wrong vs Icarus).
TEST(DesignScanClocks, ClockCellGateIsRefused) {
  auto g = build_clock_cell_flop("lgdb_clk_ccgate", /*with_enable=*/true);
  expect_refusal(*g, "unnormalized clock gate");
}

// The same cell with no enable (and div 1) is a plain buffer of its reference
// clock: nothing is dropped, so it must still be accepted.
TEST(DesignScanClocks, ClockCellWithoutEnableIsAPlainClock) {
  auto g = build_clock_cell_flop("lgdb_clk_ccbuf", /*with_enable=*/false);
  DesignScan design;
  try {
    design = scan_design(*g, {});
  } catch (const std::exception& e) {
    FAIL() << "an ungated Clock_cell was refused: " << e.what();
  }
  ASSERT_EQ(design.flops.size(), 1u);
  ASSERT_EQ(design.clocks.size(), 1u);
}

// A clock whose name is NOT a conventional spelling is still a clock, because a
// flop takes an edge from it. The name fallback in Design_clocks is for designs
// that wire no flop straight to an input; it must not become a requirement.
TEST(DesignScanClocks, UnconventionallyNamedClockStillResolves) {
  auto f = build_flops("lgdb_clk_oddname", {"tick_strobe"});
  const auto design = scan_design(*f.g, {});
  ASSERT_EQ(design.flops.size(), 1u);
  ASSERT_EQ(design.clocks.size(), 1u);
  EXPECT_FALSE(design.clocks[0].implicit);
  EXPECT_EQ(design.clocks[0].name, "tick_strobe");
}

// A design with no state resolves no domain and still gets a table, so the
// `_clock_bounds` obligation is discharged against something real rather than a
// field default.
TEST(DesignScanClocks, CombinationalDesignStillHasAClockTable) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_comb");
  auto io = lib.create_io("comb");
  io->add_input("a", 1);
  io->set_bits("a", 8);
  io->add_output("z", 1);
  io->set_bits("z", 8);
  auto g = io->create_graph();
  auto op = create_typed_node(*g, Ntype_op::Or);
  set_bits(op.create_driver_pin(0), 8);
  g->get_input_pin("a").connect_sink(op.create_sink_pin(0));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("z"));
  const auto design = scan_design(*g, {});
  EXPECT_TRUE(design.flops.empty());
  EXPECT_EQ(design.clocks.size(), 1u);
}

// The resolved domain reaches the CERTIFICATE. Resolving correctly and then
// dropping the result on the floor is indistinguishable from not resolving.
TEST(DesignScanClocks, OrdinalsAndClockTableReachTheCertificate) {
  auto f = build_flops("lgdb_clk_cert", {"clk_a", "clk_b"});
  const auto design = scan_design(*f.g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.clocks.size(), design.clocks.size());
  for (size_t i = 0; i < cert.clocks.size(); ++i) {
    EXPECT_EQ(cert.clocks[i].name, design.clocks[i].name);
  }
  ASSERT_EQ(cert.flops.size(), 2u);
  std::set<uint32_t> seen;
  for (const auto& fl : cert.flops) {
    EXPECT_LT(fl.clock, cert.clocks.size());
    seen.insert(fl.clock);
  }
  EXPECT_EQ(seen.size(), 2u) << "two independent clocks collapsed into one certificate domain";
}

// The JOIN is DESIGN-WIDE, and these three fixtures are why it has to be.
//
// Joining per memory, before the flops were scanned, was wrong in two
// directions at once -- it joined when it had no right to, and failed to join
// when it should have.

// POSITIVE: one explicit domain plus an implicit flop. The implicit element IS
// on that clock, and before the join was made design-wide nothing ever joined
// them, because no memory was involved to trigger the per-memory pass.
TEST(DesignScanClocks, OneExplicitDomainJoinsAnImplicitFlop) {
  auto f = build_flops("lgdb_clk_join_pos", {"clk", ""});
  const auto design = scan_design(*f.g, {});
  ASSERT_EQ(design.flops.size(), 2u);
  EXPECT_EQ(design.clocks.size(), 1u) << "the implicit flop kept a domain of its own";
  EXPECT_EQ(design.flops[0].clock_ordinal, design.flops[1].clock_ordinal);
  EXPECT_FALSE(design.clocks[0].implicit) << "joined to the explicit clock, not the other way round";
}

// COUNTEREXAMPLE: TWO explicit domains plus an implicit flop. There is nothing
// to join the implicit element to without guessing which, so it must KEEP its
// own domain. The per-memory version would have seen one explicit domain among
// a memory's own ports and joined to it, while the design had two.
TEST(DesignScanClocks, TwoExplicitDomainsDoNotJoinAnImplicitFlop) {
  auto f = build_flops("lgdb_clk_join_neg", {"clk_a", "clk_b", ""});
  const auto design = scan_design(*f.g, {});
  ASSERT_EQ(design.flops.size(), 3u);
  EXPECT_EQ(design.clocks.size(), 3u) << "an implicit element was guessed onto one of two explicit domains";
  std::set<uint32_t> ords;
  for (const auto& fl : design.flops) {
    ords.insert(fl.clock_ordinal);
    EXPECT_LT(fl.clock_ordinal, design.clocks.size());
  }
  EXPECT_EQ(ords.size(), 3u);
  EXPECT_EQ(std::count_if(design.clocks.begin(), design.clocks.end(), [](const ClockDomain& c) { return c.implicit; }), 1);
}

// Give the fixture's only Flop the pipeline-depth pins.
void set_pipe_depth(hhds::Graph& g, int64_t pipe_min, std::optional<int64_t> pipe_max) {
  for (auto node : g.body().nodes()) {
    if (livehd::graph_util::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    livehd::graph_util::create_const(g, *Dlop::create_integer(pipe_min)).connect_sink(node.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "pipe_min")));
    if (pipe_max) {
      livehd::graph_util::create_const(g, *Dlop::create_integer(*pipe_max)).connect_sink(node.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "pipe_max")));
    }
  }
}

// A Flop of depth d is a d-stage shift register, and a depth RANGE builds its
// minimum, as cgen, cgen_sim and LEC do: pipe_min = 3, pipe_max = 5 is three
// flops. Stage 0 reads `din`, stage 1 reads stage 0, and the cell's own flop --
// the one the graph reads -- reads stage 1. Every stage keeps the clock domain
// and width, and is named as cgen names it.
TEST(DesignScanFlops, APipelineDepthIsAChainOfItsMinimumStages) {
  auto f = build_flops("lgdb_pipe_depth", {"clk"});
  set_pipe_depth(*f.g, 3, 5);
  const auto design = scan_design(*f.g, {});
  ASSERT_EQ(design.flops.size(), 3u);
  const auto& s0 = design.flops[0];
  const auto& s1 = design.flops[1];
  const auto& q = design.flops[2];
  EXPECT_EQ(s0.raw_name, q.raw_name + "___pipe0_");
  EXPECT_EQ(s1.raw_name, q.raw_name + "___pipe1_");
  ASSERT_TRUE(s0.din && s1.din && q.din);
  EXPECT_EQ(s0.din->kind, PinKind::Input) << "stage 0 reads the cell's din";
  EXPECT_EQ(s1.din->kind, PinKind::Flop);
  EXPECT_EQ(s1.din->id, s0.id);
  EXPECT_EQ(q.din->kind, PinKind::Flop);
  EXPECT_EQ(q.din->id, s1.id) << "the cell's own flop reads the last stage";
  EXPECT_GT(s0.id, q.id) << "stage IDs come after every graph node";
  for (const auto& fl : design.flops) {
    EXPECT_EQ(fl.width, 8u);
    EXPECT_EQ(fl.clock_ordinal, q.clock_ordinal);
  }
  const auto cert = build_certificate(design, {});
  EXPECT_EQ(cert.flops.size(), 3u);
}

TEST(DesignScanFlops, ADepthOfOneIsOneFlopAndADepthOfZeroIsRefused) {
  auto one = build_flops("lgdb_pipe_depth_one", {"clk"});
  set_pipe_depth(*one.g, 1, 1);
  EXPECT_EQ(scan_design(*one.g, {}).flops.size(), 1u);
  auto zero = build_flops("lgdb_pipe_depth_zero", {"clk"});
  set_pipe_depth(*zero.g, 0, std::nullopt);
  expect_refusal(*zero.g, "a depth is at least 1");
}

// The join must not be ORDER-dependent: the implicit flop declared first must
// reach the same answer as the implicit flop declared last.
TEST(DesignScanClocks, JoinIsIndependentOfDeclarationOrder) {
  auto a = build_flops("lgdb_clk_join_o1", {"clk", ""});
  auto b = build_flops("lgdb_clk_join_o2", {"", "clk"});
  const auto da = scan_design(*a.g, {});
  const auto db = scan_design(*b.g, {});
  EXPECT_EQ(da.clocks.size(), 1u);
  EXPECT_EQ(db.clocks.size(), 1u);
  EXPECT_EQ(da.clocks[0].key, db.clocks[0].key);
}

// An OPAQUE computed clock is refused.
//
// `Design_clocks::is_clock` cannot be the test here and the first version of
// this check used it anyway: the constructor records `resolve_phase(clock_pin)`
// for EVERY flop, including a computed root, so asking whether a flop's own
// root is a clock always answers yes. The check is vacuous and this design
// would have sailed through it.
TEST(DesignScanClocks, OpaqueComputedClockIsRefused) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_opaque");
  auto io = lib.create_io("opaqueclk");
  io->add_input("a", 1);
  io->set_bits("a", 1);
  io->add_input("b", 2);
  io->set_bits("b", 1);
  io->add_input("d", 3);
  io->set_bits("d", 8);
  io->add_output("q", 1);
  io->set_bits("q", 8);
  auto g = io->create_graph();
  // A computed net -- not a design input, so the runtime has no edge to supply.
  auto xo = create_typed_node(*g, Ntype_op::Xor);
  set_bits(xo.create_driver_pin(0), 1);
  g->get_input_pin("a").connect_sink(xo.create_sink_pin(0));
  g->get_input_pin("b").connect_sink(xo.create_sink_pin(1));
  auto flop = create_typed_node(*g, Ntype_op::Flop);
  set_bits(flop.create_driver_pin(0), 8);
  g->get_input_pin("d").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")));
  xo.create_driver_pin(0).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
  flop.create_driver_pin(0).connect_sink(g->get_output_pin("q"));
  expect_refusal(*g, "an internal net rather than a design input");
}

// ---------------------------------------------------------------------------
// VALUE gates for clock-domain resolution.
//
// Every test above is about an ordinal or a refusal: WHICH domain an element
// lands in, and which designs are turned away. None says what the resolved
// metadata MEANS when the design is stepped. A resolver can assign every
// ordinal correctly and still be useless if a quiet domain commits anyway.
//
// These emit a certificate from the real scanner and hand it to Lean, which
// decides concrete steps in the kernel (`decide +kernel`). The fixture is elaborated by
// pass/lean/scripts/clock_oracle.sh.
// ---------------------------------------------------------------------------

// A two-domain design: flop A on `clk_a`, flop B on `clk_b`, each loading its
// own input. Four edge vectors cover the whole table -- neither fires, only A,
// only B, both -- which is what distinguishes a real domain from an ordinal
// that is carried but never consulted.
// Scanner-produced DCERT4, written beside the Lean oracle so the two describe
// the SAME `CertificateIR`.
//
// WHY. Every production certificate the parity and runtime gates had was
// single-domain: `clocks` of size one, every `FlopDesc.clock` and
// `MemoryDesc.clock` zero. Those runs cannot distinguish "the ordinal was
// carried" from "the field defaulted", so they do not cover the metadata
// DCERT2 added (DCERT4 carries it). These two oracles are the only places on master where the
// REAL scanner resolves more than one domain, so this is where a multi-domain
// certificate comes from -- not from a hand-built fixture, which would prove
// something about my typing rather than about the scanner.
void write_scanner_dcert(const char* var, const CertificateIR& cert) {
  const char* path = std::getenv(var);
  if (path == nullptr) {
    return;  // absent is "not requested"; it is never a silent failure
  }
  write_dcert(cert, path);
}

TEST(DesignScanClocks, TwoDomainValueOracle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_value_oracle");
  auto io = lib.create_io("clk_value_oracle");
  io->add_input("clk_a", 1);
  io->set_bits("clk_a", 1);
  io->add_input("clk_b", 2);
  io->set_bits("clk_b", 1);
  io->add_input("da", 3);
  io->set_bits("da", 8);
  io->add_input("db", 4);
  io->set_bits("db", 8);
  io->add_output("qa", 1);
  io->set_bits("qa", 8);
  io->add_output("qb", 2);
  io->set_bits("qb", 8);
  auto g = io->create_graph();
  auto mk = [&](const char* clk, const char* din, const char* q) {
    auto flop = create_typed_node(*g, Ntype_op::Flop);
    set_bits(flop.create_driver_pin(0), 8);
    g->get_input_pin(din).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")));
    g->get_input_pin(clk).connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
    flop.create_driver_pin(0).connect_sink(g->get_output_pin(q));
  };
  mk("clk_a", "da", "qa");
  mk("clk_b", "db", "qb");

  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(design.clocks.size(), 2u) << "fixture is not two-domain; the rest of this test is meaningless";
  ASSERT_EQ(design.flops.size(), 2u);
  ASSERT_NE(design.flops[0].clock_ordinal, design.flops[1].clock_ordinal);

  const char* path = std::getenv("LHD_LEAN_CLOCK_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_CLOCK_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);
  write_scanner_dcert("LHD_D4_CLOCK_DCERT", cert);

  // Input ordinals are the index in design.inputs, which is scanned order, not
  // declaration order -- build the argument vector from the scan.
  auto arg_index = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      if (design.inputs[i].name == name) {
        return i;
      }
    }
    ADD_FAILURE() << "no input named " << name;
    return 0;
  };
  const auto i_da = arg_index("da");
  const auto i_db = arg_index("db");
  // Which CERTIFICATE flop ordinal is on which domain. The emitted flop array
  // is ordered by nid, so read the mapping rather than assuming it.
  const auto ord_a = design.flops[0].clock_ordinal;
  const size_t fa = 0, fb = 1;

  auto inputs = [&](int da, int db) {
    std::ostringstream o;
    for (size_t k = 0; k < design.inputs.size(); ++k) {
      o << (k ? ", " : "") << "mk_bv 8 " << (k == i_da ? da : (k == i_db ? db : 0));
    }
    return o.str();
  };
  // Pre-state: both flops hold 7 and 9.
  const char* st0 = "(⟨#[mk_bv 8 7, mk_bv 8 9], #[]⟩ : RuntimeState)";
  auto edges = [&](bool a, bool b) {
    std::ostringstream o;
    // positional over design.clocks; ord_a is flop[0]'s domain
    o << "#[";
    for (size_t c = 0; c < design.clocks.size(); ++c) {
      const bool fire = (c == ord_a) ? a : b;
      o << (c ? ", " : "") << (fire ? "true" : "false");
    }
    o << "]";
    return o.str();
  };
  out << "\n-- VALUE GATES: a quiet domain must HOLD, a firing domain must COMMIT.\n";
  struct Case {
    bool a, b;
    int qa, qb;
    const char* why;
  };
  const Case cases[] = {
      {false, false, 7, 9,            "both quiet: both hold their pre-state"},
      { true, false, 3, 9,             "only clk_a fires: A commits, B HOLDS"},
      {false,  true, 7, 5,             "only clk_b fires: B commits, A HOLDS"},
      { true,  true, 3, 5, "both fire: simultaneous commit, same as allEdges"},
  };
  for (const auto& c : cases) {
    out << "\n-- " << c.why << "\n"
        << "example : (compileAndRun clk_value_oracle_designCert " << edges(c.a, c.b) << " #[" << inputs(3, 5) << "] " << st0 << ").nextState.flops[" << fa
        << "]! = mk_bv 8 " << c.qa << " := by decide +kernel\n"
        << "example : (compileAndRun clk_value_oracle_designCert " << edges(c.a, c.b) << " #[" << inputs(3, 5) << "] " << st0 << ").nextState.flops[" << fb
        << "]! = mk_bv 8 " << c.qb << " := by decide +kernel\n";
  }
  // allEdges must agree with the all-true vector -- the compatibility claim.
  out << "\n-- allEdges IS the all-fire vector: the preserved schedule.\n"
      << "example : allEdges clk_value_oracle_designCert = " << edges(true, true) << " := by decide +kernel\n";
  // An OUT-OF-RANGE ordinal never fires: `fires` reads e[c]? and defaults false.
  out << "\n-- A SHORT edge vector leaves the missing domain quiet (fail-safe), it does not fire it.\n"
      << "example : (compileAndRun clk_value_oracle_designCert #[] #[" << inputs(3, 5) << "] " << st0 << ").nextState.flops[" << fa
      << "]! = mk_bv 8 7 := by decide +kernel\n"
      << "example : (compileAndRun clk_value_oracle_designCert #[] #[" << inputs(3, 5) << "] " << st0 << ").nextState.flops[" << fb
      << "]! = mk_bv 8 9 := by decide +kernel\n";
  ASSERT_TRUE(out.good());
}

// A flop with a chosen reset flavour, on a chosen clock, driven from `d`.
struct ResetFlopSpec {
  const char* clk;  // clock input name
  bool async;       // asynchronous reset
  bool active_low;  // `negreset`
  int64_t init;     // reset VALUE -- deliberately non-zero in the fixture
  bool enable;      // wire an enable, to exercise reset/enable priority
};

// Build a design of reset flops, each with its own output, all reading `d`.
std::shared_ptr<hhds::Graph> build_reset_flops(std::string_view lgdb, const std::vector<ResetFlopSpec>& specs) {
  auto& lib = livehd::Hhds_graph_library::instance(std::string(lgdb));
  auto io = lib.create_io("resetfix");
  uint32_t pid = 1;
  std::set<std::string> added;
  for (const auto& sp : specs) {
    if (added.insert(sp.clk).second) {
      io->add_input(sp.clk, pid++);
      io->set_bits(sp.clk, 1);
    }
  }
  io->add_input("rst", pid++);
  io->set_bits("rst", 1);
  io->add_input("en", pid++);
  io->set_bits("en", 1);
  io->add_input("d", pid++);
  io->set_bits("d", 8);
  for (size_t i = 0; i < specs.size(); ++i) {
    io->add_output("q" + std::to_string(i), static_cast<uint32_t>(i + 1));
    io->set_bits("q" + std::to_string(i), 8);
  }
  auto g = io->create_graph();
  for (size_t i = 0; i < specs.size(); ++i) {
    const auto& sp = specs[i];
    auto flop = create_typed_node(*g, Ntype_op::Flop);
    set_bits(flop.create_driver_pin(0), 8);
    auto sink = [&](std::string_view n) { return flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, n)); };
    g->get_input_pin("d").connect_sink(sink("din"));
    g->get_input_pin("rst").connect_sink(sink("reset_pin"));
    g->get_input_pin(sp.clk).connect_sink(sink("clock_pin"));
    if (sp.enable) {
      g->get_input_pin("en").connect_sink(sink("enable"));
    }
    auto konst = [&](std::string_view n, int64_t v) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(sink(n)); };
    konst("initial", sp.init);
    konst("async", sp.async ? 1 : 0);
    konst("negreset", sp.active_low ? 1 : 0);
    flop.create_driver_pin(0).connect_sink(g->get_output_pin("q" + std::to_string(i)));
  }
  return g;
}

// RESET VALUE GATES.
//
// The whole point of resolving domains is that a QUIET clock changes what a
// reset means, and the two reset flavours part company exactly there:
//
//   * a SYNCHRONOUS reset is sampled at the edge, like `din`. With its clock
//     quiet the flop must HOLD -- it must not reset.
//   * an ASYNCHRONOUS reset acts with no edge at all, on the visible Q AND on
//     the committed state.
//
// In the one-clock model this distinction was invisible, because every clock
// fired on every step. These are the cases that only exist once domains do.
TEST(DesignScanClocks, QuietClockResetValueOracle) {
  // Four flops, two domains, every combination that matters:
  //   0: SYNC  reset, active high, reset value 7,  on clk_a
  //   1: ASYNC reset, active high, reset value 7,  on clk_a
  //   2: ASYNC reset, active LOW,  reset value 42, on clk_b
  //   3: SYNC  reset with an ENABLE, value 7,      on clk_b  (priority)
  const std::vector<ResetFlopSpec> specs{
      {"clk_a", false, false,  7, false},
      {"clk_a",  true, false,  7, false},
      {"clk_b",  true,  true, 42, false},
      {"clk_b", false, false,  7,  true},
  };
  auto g = build_reset_flops("lgdb_clk_reset_oracle", specs);
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(design.clocks.size(), 2u) << "fixture is not two-domain";
  ASSERT_EQ(design.flops.size(), 4u);

  // The scan must have kept the flavours apart; if it did not, every value
  // assertion below would still "pass" against a uniformly wrong model.
  int n_async = 0;
  for (const auto& f : design.flops) {
    n_async += f.asynchronous ? 1 : 0;
  }
  ASSERT_EQ(n_async, 2) << "the scan lost the sync/async distinction";

  const char* path = std::getenv("LHD_LEAN_RESET_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_RESET_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);

  auto ordinal_of = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      if (design.inputs[i].name == name) {
        return i;
      }
    }
    ADD_FAILURE() << "no input " << name;
    return 0;
  };
  const auto i_rst = ordinal_of("rst");
  const auto i_en = ordinal_of("en");
  const auto i_d = ordinal_of("d");
  auto inputs = [&](int rst, int en, int d) {
    std::ostringstream o;
    for (size_t k = 0; k < design.inputs.size(); ++k) {
      const int v = k == i_rst ? rst : (k == i_en ? en : (k == i_d ? d : 0));
      o << (k ? ", " : "") << "mk_bv " << (k == i_d ? 8 : 1) << " " << v;
    }
    return o.str();
  };
  // Which ordinal is clk_a? flop 0 is on it by construction.
  const auto ord_a = design.flops[0].clock_ordinal;
  auto edges = [&](bool a, bool b) {
    std::ostringstream o;
    o << "#[";
    for (size_t c = 0; c < design.clocks.size(); ++c) {
      o << (c ? ", " : "") << ((c == ord_a ? a : b) ? "true" : "false");
    }
    o << "]";
    return o.str();
  };
  // Pre-state: every flop holds 99, so a hold and a reset are distinguishable.
  const char* st = "(⟨#[mk_bv 8 99, mk_bv 8 99, mk_bv 8 99, mk_bv 8 99], #[]⟩ : RuntimeState)";

  auto emit_case = [&](const char* why, const std::string& e, const std::string& in, std::initializer_list<std::pair<int, int>> state_expect,
                       std::initializer_list<std::pair<int, int>> out_expect) {
    out << "\n-- " << why << "\n";
    for (auto [idx, want] : state_expect) {
      out << "example : ((compileAndRun resetfix_designCert " << e << " #[" << in << "] " << st << ").nextState.flops[" << idx << "]!) = mk_bv 8 " << want
          << " := by decide +kernel\n";
    }
    for (auto [idx, want] : out_expect) {
      out << "example : ((compileAndRun resetfix_designCert " << e << " #[" << in << "] " << st << ").outputs[" << idx << "]!) = mk_bv 8 " << want
          << " := by decide +kernel\n";
    }
  };

  // -- the headline: reset asserted, BOTH clocks quiet ----------------------
  // sync flops HOLD 99 (the reset is sampled at an edge that never came);
  // async flops reset, on the committed state AND on the visible Q.
  emit_case("reset asserted, both clocks QUIET: sync holds, async resets", edges(false, false), inputs(1, 1, 5),
            {
                {0, 99},
                {1,  7},
                {2, 99},
                {3, 99}
  },  // flop2 is active-LOW: rst=1 is INACTIVE
            {{0, 99}, {1, 7}, {2, 99}, {3, 99}});

  // active-LOW async with rst=0: now it is the one that resets, to 42.
  emit_case("active-LOW async reset asserted (rst=0), clocks quiet", edges(false, false), inputs(0, 1, 5),
            {
                {1, 99},
                {2, 42}
  },
            {{1, 99}, {2, 42}});

  // -- clk_a fires, reset asserted -----------------------------------------
  // the sync flop on clk_a now sees its reset at an edge.
  emit_case("clk_a fires with reset asserted: sync flop 0 resets at the edge", edges(true, false), inputs(1, 1, 5),
            {
                {0,  7},
                {1,  7},
                {3, 99}
  },
            {});

  // -- reset vs enable priority --------------------------------------------
  // flop 3 is sync with an enable. Its clock fires, reset asserted, enable OFF:
  // reset must win over a disabled enable.
  emit_case("clk_b fires, reset asserted, enable OFF: reset outranks enable", edges(false, true), inputs(1, 0, 5),
            {
                {3, 7}
  },
            {});
  // ...and with reset deasserted and the enable off, it holds rather than loading d.
  emit_case("clk_b fires, reset deasserted, enable OFF: holds, does not load d", edges(false, true), inputs(0, 0, 5),
            {
                {3, 99}
  },
            {});
  // Note rst=0 asserts flop 2's active-low async reset, which is why it is not
  // asserted on here.

  // -- no clock fires; the ACTIVE-HIGH resets are deasserted -----------------
  //
  // NOT "every flop holds". `rst=0` ASSERTS flop 2's active-LOW asynchronous
  // reset, so this row says nothing about flop 2 -- and flop 1's async reset is
  // active-high, so it is quiet here too. What is checked is the two flops whose
  // reset is deasserted at rst=0: the synchronous ones, 0 and 3.
  emit_case(
      "no edge, active-high resets deasserted: the SYNC flops 0 and 3 hold "
      "(flop 2's active-low async reset is ASSERTED at rst=0 and is covered above)",
      edges(false, false), inputs(0, 1, 5),
      {
          {0, 99},
          {3, 99}
  },
      {{0, 99}, {3, 99}});

  // -- the CHECKED runtime API, on this same artifact -----------------------
  //
  // `fires` reads `e[c]?` and defaults a missing entry to false, so a short
  // vector silently runs with domains quiet and an out-of-range ordinal silently
  // never fires. That is the right FAIL-SAFE for the interpreter and the wrong
  // thing to accept from a caller, which is what `checkRuntime` is for. These
  // assert the REJECTION, not the fallback.
  const std::string good_in = inputs(0, 1, 5);
  out << "\n-- checkDesign accepts the scanner's own certificate.\n"
      << "example : (checkDesign resetfix_designCert).isOk := by decide +kernel\n";
  out << "\n-- checkRuntime accepts a well-formed call...\n"
      << "example : (checkRuntime resetfix_designCert " << edges(true, true) << " #[" << good_in << "] " << st << ").isOk := by decide +kernel\n";
  out << "\n-- ...and REJECTS a SHORT edge vector, rather than running it quiet.\n"
      << "example : (checkRuntime resetfix_designCert #[true] #[" << good_in << "] " << st << ").isOk = false := by decide +kernel\n";
  out << "\n-- ...and an EXTRA entry, which no declared clock could consume.\n"
      << "example : (checkRuntime resetfix_designCert #[true, true, true] #[" << good_in << "] " << st << ").isOk = false := by decide +kernel\n";
  out << "\n-- ...and a state whose flop count disagrees with the design.\n"
      << "example : (checkRuntime resetfix_designCert " << edges(true, true) << " #[" << good_in
      << "] (⟨#[mk_bv 8 99], #[]⟩ : RuntimeState)).isOk = false := by decide +kernel\n";
  out << "\n-- ...and an input array shorter than the declared arity.\n"
      << "example : (checkRuntime resetfix_designCert " << edges(true, true) << " #[] " << st << ").isOk = false := by decide +kernel\n";

  // An out-of-range clock ORDINAL is a property of the certificate, so it is
  // checkDesign's to refuse. Built by hand from the scanner's own cert.
  out << "\n-- A flop on an undeclared clock ordinal is refused by checkDesign.\n"
      << "def resetfix_badOrdinal : DesignCert :=\n"
      << "  { resetfix_designCert with\n"
      << "    flops := resetfix_designCert.flops.map (fun f => { f with clock := 99 }) }\n"
      << "example : (checkDesign resetfix_badOrdinal).isOk = false := by decide +kernel\n"
      << "example : (designErrors resetfix_badOrdinal).map SimError.tag"
         " = some \"flopClockOutOfRange\" := by decide +kernel\n";

  // -- allEdges versus the PRESERVED schedule, on this artifact -------------
  //
  // The compatibility claim is that the emitted two-argument step reproduces the
  // old every-step interpreter. On a TWO-DOMAIN design that is a real statement:
  // it says firing both domains together is what the clockless model did.
  out << "\n-- allEdges IS every domain firing.\n"
      << "example : allEdges resetfix_designCert = " << edges(true, true) << " := by decide +kernel\n";
  out << "\n-- and the emitted step agrees with the preserved interpreter here.\n"
      << "example : resetfix_step #[" << good_in << "] " << st << " = interpretDesignLegacy resetfix_designCert #[" << good_in << "] " << st
      << " := resetfix_step_legacy_correct _ _\n";
  // -- DIRECT versus COMPILED, on the reset artifact ------------------------
  //
  // Reset flavour is exactly where two implementations are most likely to
  // drift: the direct interpreter applies an async reset without an edge, the
  // compiled residual has to encode that in its binding order. Compared across
  // every edge vector, with the reset both asserted and deasserted.
  out << "\n-- direct vs compiled, every edge vector, reset asserted and not.\n";
  for (int ea = 0; ea < 2; ++ea) {
    for (int eb = 0; eb < 2; ++eb) {
      for (int r = 0; r < 2; ++r) {
        out << "example : diffStep resetfix_designCert resetfix_residual " << edges(ea != 0, eb != 0) << " #[" << inputs(r, 1, 5) << "] " << st
            << " [] = none := by decide +kernel\n";
      }
    }
  }
  // A MULTI-STEP trace: reset, then release and load, then hold.
  out << "\n-- ...and across a reset / load / hold trace.\n"
      << "example : diffTrace resetfix_designCert resetfix_residual [] " << st << "\n"
      << "            [⟨" << edges(true, true) << ", #[" << inputs(1, 1, 5) << "]⟩,\n"
      << "             ⟨" << edges(true, true) << ", #[" << inputs(0, 1, 5) << "]⟩,\n"
      << "             ⟨" << edges(false, false) << ", #[" << inputs(0, 1, 5) << "]⟩] 0 = none"
      << " := by decide +kernel\n";
  // EXPECTED values along that trace, so agreement is not the only claim.
  out << "\n-- and the trace's expected values: reset to 7, then load 5, then HOLD 5\n"
      << "-- while the clock is quiet.\n"
      << "def resetfix_afterReset : RuntimeState :=\n"
      << "  (compileAndRun resetfix_designCert " << edges(true, true) << " #[" << inputs(1, 1, 5) << "] " << st << ").nextState\n"
      << "example : (resetfix_afterReset.flops[0]!) = mk_bv 8 7 := by decide +kernel\n"
      << "def resetfix_afterLoad : RuntimeState :=\n"
      << "  (compileAndRun resetfix_designCert " << edges(true, true) << " #[" << inputs(0, 1, 5) << "] resetfix_afterReset).nextState\n"
      << "example : (resetfix_afterLoad.flops[0]!) = mk_bv 8 5 := by decide +kernel\n"
      << "example : ((compileAndRun resetfix_designCert " << edges(false, false) << " #[" << inputs(0, 1, 5)
      << "] resetfix_afterLoad).nextState.flops[0]!) = mk_bv 8 5 := by decide +kernel\n";

  out << "\n-- A QUIET domain is NOT the legacy schedule -- the two differ, which is\n"
      << "-- the whole content of resolving domains.\n"
      << "example : (compileAndRun resetfix_designCert " << edges(true, false) << " #[" << inputs(1, 1, 5) << "] " << st << ").nextState.flops[3]!\n"
      << "        ≠ (interpretDesignLegacy resetfix_designCert #[" << inputs(1, 1, 5) << "] " << st << ").nextState.flops[3]! := by decide +kernel\n";
  ASSERT_TRUE(out.good());
}

// MEMORY VALUE GATES across quiet and firing domains.
//
// A memory commits on its own clock, and a synchronous read is a REGISTER that
// commits on its port's clock. Both only become observable once a domain can be
// quiet: with every clock firing, a write that commits and a write that is held
// look identical on the next read.
//
// The fixture is a 4-entry RAM on `clk_a` with one write port and one
// synchronous read port, plus a synchronous ROM on `clk_b`, all from the real
// scanner.
std::shared_ptr<hhds::Graph> build_mem_fixture(std::string_view lgdb, bool read_port_clocked, int64_t wensize = 1, int64_t fwd = 0,
                                               // Which input drives the RAM. The default keeps every
                                               // existing caller on `clk_a`; `swap_mem_clock` puts the
                                               // RAM on `clk_b` and the ROM on `clk_a`, which is the
                                               // only way to get a MemoryDesc off ordinal 0.
                                               bool swap_mem_clock = false,
                                               // Number the read port 0 and the write port 1, so a
                                               // memory clock taken from the first port with a domain
                                               // (not the first WRITE port) is caught.
                                               bool read_port_first = false,
                                               // Clock the read port on THIS input instead (it
                                               // overrides `read_port_clocked`): a memory whose two
                                               // ports carry two different clocks of their own.
                                               const char* read_port_clock = nullptr) {
  auto& lib = livehd::Hhds_graph_library::instance(std::string(lgdb));
  auto io = lib.create_io("memfix");
  uint32_t pid = 1;
  for (const char* n : {"clk_a", "clk_b", "we", "re"}) {
    io->add_input(n, pid++);
    // The write enable carries ONE BIT PER LANE: memory_lowering emits
    // MemWriteBE when wensize > 1 and resizes `enable` to wensize.
    io->set_bits(n, std::string_view(n) == "we" ? static_cast<uint32_t>(wensize) : 1u);
  }
  io->add_input("waddr", pid++);
  io->set_bits("waddr", 2);
  io->add_input("raddr", pid++);
  io->set_bits("raddr", 2);
  io->add_input("wdata", pid++);
  io->set_bits("wdata", 8);
  io->add_input("romaddr", pid++);
  io->set_bits("romaddr", 2);
  io->add_output("rdata", 1);
  io->set_bits("rdata", 8);
  io->add_output("romdata", 2);
  io->set_bits("romdata", 8);
  auto g = io->create_graph();

  // -- the RAM: write port 0, synchronous read port 1, both on clk_a ---------
  auto ram = create_proven_memory(*g);
  const uint32_t wport = read_port_first ? 1 : 0;
  const uint32_t rport = 1 - wport;
  // The read port's data output: pin (#write ports + read ordinal) = 1, which
  // does not depend on the port numbering (graph_access).
  set_bits(ram.create_driver_pin(1), 8);
  // Memory pins are PER PORT: pid = base + port * Memory_port_stride, which is
  // how parse_memory_info recovers the port id (raw_pid / stride).
  const auto mstride = static_cast<uint32_t>(Ntype::Memory_port_stride);
  auto rsink = [&](std::string_view n, uint32_t port) { return ram.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + port * mstride); };
  auto rconst
      = [&](std::string_view n, int64_t v, uint32_t port = 0) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(rsink(n, port)); };
  rconst("bits", 8);
  rconst("size", 4);
  rconst("type", 1);  // synchronous read
  rconst("wensize", wensize);
  rconst("fwd", fwd);  // 0 = no forwarding: a read sees committed contents
  rconst("posclk", 1);
  // port 0 = WRITE, port 1 = synchronous READ (swapped by read_port_first).
  rconst("rdport", 0, wport);
  rconst("rdport", 1, rport);
  g->get_input_pin("waddr").connect_sink(rsink("addr", wport));
  g->get_input_pin("wdata").connect_sink(rsink("din", wport));
  g->get_input_pin("we").connect_sink(rsink("enable", wport));
  g->get_input_pin("raddr").connect_sink(rsink("addr", rport));
  g->get_input_pin("re").connect_sink(rsink("enable", rport));
  const char* ram_clk = swap_mem_clock ? "clk_b" : "clk_a";
  const char* rom_clk = swap_mem_clock ? "clk_a" : "clk_b";
  g->get_input_pin(ram_clk).connect_sink(rsink("clock_pin", wport));
  if (read_port_clock != nullptr) {
    g->get_input_pin(read_port_clock).connect_sink(rsink("clock_pin", rport));
  } else if (read_port_clocked) {
    g->get_input_pin(ram_clk).connect_sink(rsink("clock_pin", rport));
  }
  ram.create_driver_pin(1).connect_sink(g->get_output_pin("rdata"));

  // -- the ROM on the OTHER domain -----------------------------------------
  auto rom = create_proven_memory(*g);
  set_bits(rom.create_driver_pin(0), 8);
  auto osink = [&](std::string_view n) { return rom.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n)); };
  auto oconst = [&](std::string_view n, int64_t v) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(osink(n)); };
  oconst("bits", 8);
  oconst("size", 3);
  oconst("type", 1);  // synchronous ROM: a registered read
  oconst("rdport", 1);
  oconst("initial", 0x030201);
  g->get_input_pin("romaddr").connect_sink(osink("addr"));
  g->get_input_pin("re").connect_sink(osink("enable"));
  g->get_input_pin(rom_clk).connect_sink(osink("clock_pin"));
  rom.create_driver_pin(0).connect_sink(g->get_output_pin("romdata"));

  return g;
}

// A memory whose ports land on DIFFERENT domains keeps each port's domain; none
// is merged into another.
//
// Here the write port is on `clk_a` and the synchronous read port on `clk_b`
// (the ROM's clock), each by a clock pin of its own. Before decision #9 the
// memory was refused, because one `MemoryDesc` carried one clock. Now the IMAGE
// commits on the write port's domain and the read port's register on its own.
// Both port orders are checked: with the read port numbered first, a memory
// clock taken from the first port with a domain would be the READ clock.
TEST(DesignScanClocks, MixedDomainMemoryKeepsEachPortsDomain) {
  for (const bool read_first : {false, true}) {
    SCOPED_TRACE(read_first ? "read port 0, write port 1" : "write port 0, read port 1");
    auto g = build_mem_fixture(read_first ? "lgdb_clk_mem_mixed_rw" : "lgdb_clk_mem_mixed",
                               /*read_port_clocked=*/false,
                               /*wensize=*/1,
                               /*fwd=*/0,
                               /*swap_mem_clock=*/false, read_first,
                               /*read_port_clock=*/"clk_b");
    DesignScan design;
    try {
      design = scan_design(*g, {});
    } catch (const std::exception& e) {
      FAIL() << "a memory with ports on two domains was refused: " << e.what();
    }
    const Memory* ram = nullptr;
    for (const auto& [id, m] : design.memories) {
      if (!m.is_rom) {
        ram = &m;
      }
    }
    ASSERT_NE(ram, nullptr);
    ASSERT_EQ(ram->write_ports.size(), 1u);
    ASSERT_EQ(ram->read_ports.size(), 1u);
    const auto& wp = ram->ports.at(ram->write_ports[0]);
    const auto& rp = ram->ports.at(ram->read_ports[0]);
    ASSERT_TRUE(wp.has_domain);
    ASSERT_TRUE(rp.has_domain) << "a synchronous read commits, so it has a domain";
    EXPECT_EQ(rp.port_id < wp.port_id, read_first);
    EXPECT_NE(wp.clock_ordinal, rp.clock_ordinal) << "the two ports were merged onto one domain";
    EXPECT_EQ(design.clocks.at(wp.clock_ordinal).name, "clk_a");
    EXPECT_EQ(design.clocks.at(rp.clock_ordinal).name, "clk_b");
    EXPECT_EQ(ram->clock_ordinal, wp.clock_ordinal) << "the image must commit on the WRITE port's domain";

    const auto cert = build_certificate(design, {});
    ASSERT_EQ(cert.memories.size(), 1u) << "the ROM carries no MemoryDesc";
    EXPECT_EQ(cert.memories[0].clock, wp.clock_ordinal);
    EXPECT_TRUE(cert.memories[0].commits.empty()) << "one write domain needs no commit table";
    bool read_reg = false;
    for (const auto& f : cert.flops) {
      read_reg = read_reg || f.clock == rp.clock_ordinal;
    }
    EXPECT_TRUE(read_reg) << "no register on the read port's domain";
  }
}

// A memory port with NO clock pin of its own commits on the memory's clock --
// the first port that carries one -- not on the implicit clock. That is how
// cgen and pass/lec read the cell, and how tolg builds it: one clock, on port
// 0's block, for every port.
//
// The fixture is the one above with the read port's clock pin left open, in a
// design with TWO explicit clocks (the RAM's `clk_a`, the ROM's `clk_b`). The
// design-wide join folds an implicit element into a unique explicit domain, so
// with one clock this case came out right by accident; with two it does not
// guess, and the read port used to become a third, implicit domain that no
// input drives -- its register committing on a clock the RTL does not have.
// Both port orders: with the read port first, the memory's clock is still the
// first port that HAS one.
TEST(DesignScanClocks, UnclockedMemoryPortTakesTheMemorysClock) {
  for (const bool read_first : {false, true}) {
    SCOPED_TRACE(read_first ? "read port 0, write port 1" : "write port 0, read port 1");
    auto g = build_mem_fixture(read_first ? "lgdb_clk_mem_base_rw" : "lgdb_clk_mem_base",
                               /*read_port_clocked=*/false,
                               /*wensize=*/1,
                               /*fwd=*/0,
                               /*swap_mem_clock=*/false, read_first);
    DesignScan design;
    try {
      design = scan_design(*g, {});
    } catch (const std::exception& e) {
      FAIL() << "refused: " << e.what();
    }
    ASSERT_EQ(design.clocks.size(), 2u) << "a port with no clock pin of its own made a domain of its own";
    for (const auto& c : design.clocks) {
      EXPECT_FALSE(c.implicit) << "an implicit domain in a design whose every element names its clock";
    }
    const Memory* ram = nullptr;
    for (const auto& [id, m] : design.memories) {
      if (!m.is_rom) {
        ram = &m;
      }
    }
    ASSERT_NE(ram, nullptr);
    const auto& wp = ram->ports.at(ram->write_ports.at(0));
    const auto& rp = ram->ports.at(ram->read_ports.at(0));
    ASSERT_TRUE(wp.has_domain);
    ASSERT_TRUE(rp.has_domain);
    EXPECT_EQ(design.clocks.at(wp.clock_ordinal).name, "clk_a");
    EXPECT_EQ(rp.clock_ordinal, wp.clock_ordinal) << "the read port did not take the memory's clock";
    EXPECT_EQ(ram->clock_ordinal, wp.clock_ordinal);

    const auto cert = build_certificate(design, {});
    ASSERT_EQ(cert.memories.size(), 1u);
    EXPECT_EQ(cert.memories[0].clock, wp.clock_ordinal);
    EXPECT_TRUE(cert.memories[0].commits.empty());
    for (const auto& f : cert.flops) {
      EXPECT_LT(f.clock, cert.clocks.size());
    }
  }
}

// A memory with two per-entry write ports, in a design with two clocks: the
// flop `q` on `clk_a`, the memory on `clk_b`. This is the shape tolg gives a
// Pyrope reg array `reg pm:[4]U8:[clock_pin=clk_b]` written twice: the clock
// on port 0's block only, the second write port with no clock pin. With
// `whole_array`, port 0 carries only the clock and the writes are ports 1 and
// 2 (the cell's `update`/`update_enable` are a bulk clear, `all` reads the
// whole array); without it, port 0 is the first write and port 2 an
// asynchronous read. `second_clock` gives the second write port a clock pin
// of its own on that input: a memory really written on two domains.
std::shared_ptr<hhds::Graph> build_two_write_fixture(std::string_view lgdb, bool whole_array, const char* second_clock = nullptr) {
  auto& lib = livehd::Hhds_graph_library::instance(std::string(lgdb));
  auto io = lib.create_io("twowrite");
  uint32_t pid = 1;
  auto in = [&](const char* n, uint32_t bits) {
    io->add_input(n, pid++);
    io->set_bits(n, bits);
  };
  in("clk_a", 1);
  in("clk_b", 1);
  in("we0", 1);
  in("we1", 1);
  in("clr", 1);
  in("a0", 2);
  in("a1", 2);
  in("d0", 8);
  in("d1", 8);
  in("ra", 2);
  in("d", 8);
  io->add_output("q", 1);
  io->set_bits("q", 8);
  io->add_output("rdata", 2);
  io->set_bits("rdata", whole_array ? 32 : 8);
  auto g = io->create_graph();

  auto flop = create_typed_node(*g, Ntype_op::Flop);
  set_bits(flop.create_driver_pin(0), 8);
  g->get_input_pin("d").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "din")));
  g->get_input_pin("clk_a").connect_sink(flop.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Flop, "clock_pin")));
  flop.create_driver_pin(0).connect_sink(g->get_output_pin("q"));

  auto mem = create_proven_memory(*g);
  const auto mstride = static_cast<uint32_t>(Ntype::Memory_port_stride);
  auto msink = [&](std::string_view n, uint32_t port = 0) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + port * mstride); };
  auto mconst
      = [&](std::string_view n, int64_t v, uint32_t port = 0) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(msink(n, port)); };
  mconst("bits", 8);
  mconst("size", 4);
  mconst("type", 0);
  mconst("wensize", 1);
  mconst("fwd", 0);
  mconst("posclk", 1);
  g->get_input_pin("clk_b").connect_sink(msink("clock_pin", 0));
  const uint32_t w0 = whole_array ? 1 : 0;
  const uint32_t w1 = w0 + 1;
  mconst("rdport", 0, w0);
  g->get_input_pin("a0").connect_sink(msink("addr", w0));
  g->get_input_pin("d0").connect_sink(msink("din", w0));
  g->get_input_pin("we0").connect_sink(msink("enable", w0));
  mconst("rdport", 0, w1);
  g->get_input_pin("a1").connect_sink(msink("addr", w1));
  g->get_input_pin("d1").connect_sink(msink("din", w1));
  g->get_input_pin("we1").connect_sink(msink("enable", w1));
  if (second_clock != nullptr) {
    g->get_input_pin(second_clock).connect_sink(msink("clock_pin", w1));
  }
  if (whole_array) {
    livehd::graph_util::create_const(*g, *Dlop::create_integer(0)).connect_sink(msink("update"));
    g->get_input_pin("clr").connect_sink(msink("update_enable"));
    auto all = mem.create_driver_pin(Ntype::Memory_readall_pid);
    set_bits(all, 32);
    all.connect_sink(g->get_output_pin("rdata"));
  } else {
    mconst("rdport", 1, 2);
    g->get_input_pin("ra").connect_sink(msink("addr", 2));
    livehd::graph_util::create_const(*g, *Dlop::create_integer(1)).connect_sink(msink("enable", 2));
    // the read's data output: pin (#write ports + read ordinal) = 2
    set_bits(mem.create_driver_pin(2), 8);
    mem.create_driver_pin(2).connect_sink(g->get_output_pin("rdata"));
  }
  return g;
}

// The report this regression comes from: a whole-array memory with two
// per-entry write ports, in a module with two clocks, was refused as "ports
// commit on more than one clock domain" although every port is on `clk_b` and
// cgen clocks the cell on `clk_b`. And the plain memory of the same shape was
// exported with a commit table for a third, implicit clock: its second write
// committed only when a clock no input drives fired. Both now commit on
// `clk_b` alone, with no commit table and no implicit domain.
TEST(DesignScanClocks, SharedClockTwoWriteMemoryOnTwoClockDesign) {
  for (const bool whole : {false, true}) {
    SCOPED_TRACE(whole ? "whole-array cell" : "per-entry memory");
    auto g = build_two_write_fixture(whole ? "lgdb_clk_two_write_wa" : "lgdb_clk_two_write", whole);
    DesignScan design;
    try {
      design = scan_design(*g, {});
    } catch (const std::exception& e) {
      FAIL() << "the scan refused: " << e.what();
    }
    ASSERT_EQ(design.clocks.size(), 2u);
    for (const auto& c : design.clocks) {
      EXPECT_FALSE(c.implicit) << "a write port with no clock pin made an implicit domain";
    }
    ASSERT_EQ(design.memories.size(), 1u);
    const auto& m = design.memories.begin()->second;
    EXPECT_EQ(m.whole_array, whole);
    ASSERT_EQ(m.write_ports.size(), 2u);
    EXPECT_EQ(design.clocks.at(m.clock_ordinal).name, "clk_b");
    for (const auto& p : m.ports) {
      if (p.has_domain) {
        EXPECT_EQ(p.clock_ordinal, m.clock_ordinal) << "port " << p.port_id << " is not on the memory's clock";
      }
    }
    CertificateIR cert;
    try {
      cert = build_certificate(design, {});
    } catch (const std::exception& e) {
      FAIL() << "the certificate was refused: " << e.what();
    }
    ASSERT_EQ(cert.memories.size(), 1u);
    EXPECT_EQ(cert.memories[0].clock, m.clock_ordinal);
    EXPECT_TRUE(cert.memories[0].commits.empty()) << "one clock needs no commit table";
    ASSERT_EQ(cert.flops.size(), 1u);
    EXPECT_NE(cert.flops[0].clock, cert.memories[0].clock) << "the flop is on clk_a";
  }
}

// Controls: the same memory with its second write port on `clk_a` by a clock
// pin of its own IS written on two domains. A whole-array cell still cannot
// say that (one bulk update and one reset need one clock) and is refused; a
// per-entry memory still gets its commit table, one entry per clock firing
// alone.
TEST(DesignScanClocks, TwoDomainTwoWriteMemoryStillRefusedOrTabled) {
  {
    auto g = build_two_write_fixture("lgdb_clk_two_write_wa_2d", /*whole_array=*/true, "clk_a");
    const auto design = scan_design(*g, {});
    try {
      (void)build_certificate(design, {});
      ADD_FAILURE() << "a whole-array cell written on two clocks was accepted";
    } catch (const std::exception& e) {
      EXPECT_NE(std::string(e.what()).find("more than one clock domain"), std::string::npos) << e.what();
    }
  }
  {
    auto g = build_two_write_fixture("lgdb_clk_two_write_2d", /*whole_array=*/false, "clk_a");
    const auto design = scan_design(*g, {});
    ASSERT_EQ(design.clocks.size(), 2u);
    const auto cert = build_certificate(design, {});
    ASSERT_EQ(cert.memories.size(), 1u);
    EXPECT_EQ(cert.memories[0].commits.size(), 2u) << "two write domains: one entry per clock firing alone";
  }
}

// A scanner-resolved certificate whose MEMORY commits on a NON-DEFAULT domain.
//
// Every production certificate the runtime and parity gates had was
// single-domain, and `MemoryQuietDomainValueOracle` -- the only multi-domain
// memory case on master -- happens to land its `MemoryDesc` on ordinal 0. So
// neither covers a carried memory domain: a reader that dropped
// `MemoryDesc.clock` entirely would pass both. This builds the same fixture
// with the RAM on the other clock and REQUIRES the ordinal to be non-zero, so
// the coverage cannot be satisfied by a defaulted field.
TEST(DesignScanClocks, MemoryNonDefaultDomainCertificate) {
  auto g = build_mem_fixture("lgdb_clk_mem_nondefault",
                             /*read_port_clocked=*/true,
                             /*wensize=*/1,
                             /*fwd=*/0,
                             /*swap_mem_clock=*/true);
  DesignScan design;
  try {
    design = scan_design(*g, {});
  } catch (const std::exception& e) {
    FAIL() << "fixture refused by the scanner: " << e.what();
  }
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(design.clocks.size(), 2u) << "the fixture must resolve two domains";
  ASSERT_EQ(cert.memories.size(), 1u) << "the ROM carries no MemoryDesc";
  EXPECT_NE(cert.memories[0].clock, 0u) << "the memory landed on ordinal 0; this case exists to cover a NON-default "
                                           "commit domain, and a defaulted field would satisfy it silently";
  // The clock table the ordinal indexes into, so the row can be read.
  ASSERT_LT(cert.memories[0].clock, cert.clocks.size());
  write_scanner_dcert("LHD_D4_MEM_B_DCERT", cert);
  // The Lean literal for the SAME certificate, so the parity gate can compare
  // the two emitters on a multi-domain design rather than only on one-clock
  // production artifacts.
  if (const char* lit = std::getenv("LHD_D4_MEM_B_FIXTURE")) {
    std::ofstream lout(lit);
    emit_design_cert(design, cert, lout);
  }
}

TEST(DesignScanClocks, MemoryQuietDomainValueOracle) {
  auto g = build_mem_fixture("lgdb_clk_mem_oracle", /*read_port_clocked=*/true);
  DesignScan design;
  try {
    design = scan_design(*g, {});
  } catch (const std::exception& e) {
    GTEST_SKIP() << "fixture refused by the scanner: " << e.what();
  }
  const auto cert = build_certificate(design, {});
  ASSERT_GE(design.clocks.size(), 1u);

  const char* path = std::getenv("LHD_LEAN_MEM_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_MEM_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);
  write_scanner_dcert("LHD_D4_MEM_DCERT", cert);
  // Record what the scan actually resolved, so the oracle's assertions can be
  // read against it rather than against what the fixture intended.
  out << "\n-- scan: " << design.clocks.size() << " clock(s), " << design.memories.size() << " memory/memories, " << cert.flops.size()
      << " certificate flop(s)\n";
  for (size_t i = 0; i < design.clocks.size(); ++i) {
    out << "--   clock " << i << " = " << design.clocks[i].name << (design.clocks[i].implicit ? " (implicit)" : "") << "\n";
  }
  ASSERT_EQ(design.clocks.size(), 2u);
  ASSERT_EQ(cert.memories.size(), 1u) << "the ROM should carry no MemoryDesc";
  ASSERT_EQ(cert.flops.size(), 2u) << "two synthetic synchronous-read registers";
  // R15: a synthetic read register inherits its PORT's domain. Assert it before
  // any value case, or the cases below would pass against a model that put both
  // registers on one clock.
  ASSERT_NE(cert.flops[0].clock, cert.flops[1].clock) << "the RAM and ROM read registers collapsed onto one domain";
  ASSERT_EQ(cert.memories[0].clock, cert.flops[0].clock) << "the RAM's image and its read register disagree on the domain";

  auto ordinal_of = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      if (design.inputs[i].name == name) {
        return i;
      }
    }
    ADD_FAILURE() << "no input " << name;
    return 0;
  };
  struct In {
    const char* name;
    int value;
    int width;
  };
  auto inputs = [&](std::initializer_list<In> set) {
    std::map<size_t, std::pair<int, int>> by;
    for (const auto& v : set) {
      by[ordinal_of(v.name)] = {v.value, v.width};
    }
    std::ostringstream o;
    for (size_t k = 0; k < design.inputs.size(); ++k) {
      const auto it = by.find(k);
      const int w = it != by.end() ? it->second.second : static_cast<int>(design.inputs[k].width);
      const int v = it != by.end() ? it->second.first : 0;
      o << (k ? ", " : "") << "mk_bv " << w << " " << v;
    }
    return o.str();
  };
  const auto ord_a = cert.memories[0].clock;  // clk_a
  auto edges = [&](bool a, bool b) {
    std::ostringstream o;
    o << "#[";
    for (size_t c = 0; c < design.clocks.size(); ++c) {
      o << (c ? ", " : "") << ((c == ord_a ? a : b) ? "true" : "false");
    }
    o << "]";
    return o.str();
  };
  // Pre-state: both read registers hold 99; the RAM image is all 7s.
  const char* st = "(⟨#[mk_bv 8 99, mk_bv 8 99], #[fun _ => mk_bv 8 7]⟩ : RuntimeState)";
  const auto wr = inputs({
      {     "we",  1, 1},
      {     "re",  1, 1},
      {  "waddr",  2, 2},
      {  "wdata", 55, 8},
      {  "raddr",  2, 2},
      {"romaddr",  1, 2}
  });

  out << "\n-- MEMORY VALUE GATES.\n";
  out << "-- A write commits on the MEMORY's clock; a synchronous read is a\n"
      << "-- REGISTER that commits on its PORT's clock. Both are invisible while\n"
      << "-- every domain fires, which is why they are only testable now.\n";

  // 1. clk_a QUIET: the write must NOT commit, at ANY address.
  out << "\n-- clk_a quiet: the write does not commit. Checked at EVERY address.\n";
  for (int a = 0; a < 4; ++a) {
    out << "example : ((compileAndRun memfix_designCert " << edges(false, true) << " #[" << wr << "] " << st << ").nextState.mems[0]! (" << a
        << " : Int)) = mk_bv 8 7 := by decide +kernel\n";
  }
  // 2. clk_a FIRES: the write lands at waddr=2 and nowhere else.
  out << "\n-- clk_a fires: the write lands at address 2, and ONLY there.\n";
  for (int a = 0; a < 4; ++a) {
    out << "example : ((compileAndRun memfix_designCert " << edges(true, false) << " #[" << wr << "] " << st << ").nextState.mems[0]! (" << a
        << " : Int)) = mk_bv 8 " << (a == 2 ? 55 : 7) << " := by decide +kernel\n";
  }
  // 3. the read REGISTERS, independently per domain.
  out << "\n-- Read registers: each commits on its own port's clock.\n"
      << "-- clk_a quiet, clk_b fires: the RAM register HOLDS 99, the ROM register loads.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(false, true) << " #[" << wr << "] " << st
      << ").nextState.flops[0]!) = mk_bv 8 99 := by decide +kernel\n"
      << "-- clk_a fires, clk_b quiet: the ROM register HOLDS 99.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, false) << " #[" << wr << "] " << st
      << ").nextState.flops[1]!) = mk_bv 8 99 := by decide +kernel\n"
      << "-- both quiet: neither moves.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(false, false) << " #[" << wr << "] " << st
      << ").nextState.flops[0]!) = mk_bv 8 99 := by decide +kernel\n"
      << "example : ((compileAndRun memfix_designCert " << edges(false, false) << " #[" << wr << "] " << st
      << ").nextState.flops[1]!) = mk_bv 8 99 := by decide +kernel\n";
  // 4. a disabled write does not commit even when its clock fires.
  const auto nowr = inputs({
      {     "we",  0, 1},
      {     "re",  1, 1},
      {  "waddr",  2, 2},
      {  "wdata", 55, 8},
      {  "raddr",  2, 2},
      {"romaddr",  1, 2}
  });
  out << "\n-- enable off with the clock FIRING: still no commit.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << nowr << "] " << st
      << ").nextState.mems[0]! (2 : Int)) = mk_bv 8 7 := by decide +kernel\n";

  // 5. the CHECKED API on memory shapes.
  out << "\n-- checkRuntime rejects a state whose MEMORY count disagrees.\n"
      << "example : (checkRuntime memfix_designCert " << edges(true, true) << " #[" << wr
      << "] (⟨#[mk_bv 8 99, mk_bv 8 99], #[]⟩ : RuntimeState)).isOk = false := by decide +kernel\n";
  out << "\n-- checkDesign refuses a memory on an undeclared clock ordinal.\n"
      << "def memfix_badMemClock : DesignCert :=\n"
      << "  { memfix_designCert with\n"
      << "    memories := memfix_designCert.memories.map (fun m => { m with clock := 99 }) }\n"
      << "example : (designErrors memfix_badMemClock).map SimError.tag"
         " = some \"memClockOutOfRange\" := by decide +kernel\n";

  // 6. allEdges agrees with the preserved interpreter on THIS artifact too.
  out << "\n-- allEdges is every domain firing, and the emitted step matches the\n"
      << "-- preserved interpreter on a design with memory.\n"
      << "example : allEdges memfix_designCert = " << edges(true, true) << " := by decide +kernel\n"
      << "example : memfix_step #[" << wr << "] " << st << " = interpretDesignLegacy memfix_designCert #[" << wr << "] " << st
      << " := memfix_step_legacy_correct _ _\n";

  // -- DIRECT versus COMPILED ----------------------------------------------
  //
  // `diffStep` runs the CHECKED direct interpreter against the compiled
  // residual and reports the first disagreement. Until now the `Direct*`
  // modules had never been exercised on a scanner-produced design at all
  // (R14.2), so this is the first time the two implementations are compared on
  // one.
  //
  // DISTINGUISHABLE CELLS. The RAM starts at [11,22,33,44] rather than a
  // uniform fill, so a read wired to the wrong address is observable; a uniform
  // image would agree on both sides while being read from the wrong place.
  const char* dst
      = "(⟨#[mk_bv 8 99, mk_bv 8 99], "
        "#[fun a => if a = 0 then mk_bv 8 11 else if a = 1 then mk_bv 8 22 "
        "else if a = 2 then mk_bv 8 33 else mk_bv 8 44]⟩ : RuntimeState)";
  out << "\n-- direct vs compiled, every edge vector, sampling EVERY tiny address.\n";
  for (int ea = 0; ea < 2; ++ea) {
    for (int eb = 0; eb < 2; ++eb) {
      out << "example : diffStep memfix_designCert memfix_residual " << edges(ea != 0, eb != 0) << " #[" << wr << "] " << dst
          << " [0,1,2,3] = none := by decide +kernel\n";
    }
  }
  // ...and with the write disabled, so a spurious commit on either side shows.
  out << "example : diffStep memfix_designCert memfix_residual " << edges(true, true) << " #[" << nowr << "] " << dst
      << " [0,1,2,3] = none := by decide +kernel\n";

  // EXPECTED LOADED VALUES, not just agreement. Two implementations can agree
  // and both be wrong; these pin what the registers must actually hold.
  const auto rd3 = inputs({
      {     "we", 0, 1},
      {     "re", 1, 1},
      {  "waddr", 0, 2},
      {  "wdata", 0, 8},
      {  "raddr", 3, 2},
      {"romaddr", 2, 2}
  });
  out << "\n-- The RAM read register LOADS the addressed cell (raddr=3 -> 44),\n"
      << "-- and the ROM register loads its entry (romaddr=2 -> 3).\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << rd3 << "] " << dst
      << ").nextState.flops[0]!) = mk_bv 8 44 := by decide +kernel\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << rd3 << "] " << dst
      << ").nextState.flops[1]!) = mk_bv 8 3 := by decide +kernel\n";
  const auto rd1 = inputs({
      {     "we", 0, 1},
      {     "re", 1, 1},
      {  "waddr", 0, 2},
      {  "wdata", 0, 8},
      {  "raddr", 1, 2},
      {"romaddr", 0, 2}
  });
  out << "-- a DIFFERENT address loads a different cell -- the read is really wired.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << rd1 << "] " << dst
      << ").nextState.flops[0]!) = mk_bv 8 22 := by decide +kernel\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << rd1 << "] " << dst
      << ").nextState.flops[1]!) = mk_bv 8 1 := by decide +kernel\n";

  // MULTI-STEP TRACE. `fwd` is 0, so a read on the SAME step as a write to the
  // same address sees the OLD contents, and the new value only appears on the
  // following step. One step cannot distinguish that from a broken write.
  const auto w2 = inputs({
      {     "we",  1, 1},
      {     "re",  1, 1},
      {  "waddr",  1, 2},
      {  "wdata", 77, 8},
      {  "raddr",  1, 2},
      {"romaddr",  0, 2}
  });
  out << "\n-- No forwarding: the committing step reads the OLD cell (22), and the\n"
      << "-- new value (77) appears only on the NEXT read.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << w2 << "] " << dst
      << ").nextState.flops[0]!) = mk_bv 8 22 := by decide +kernel\n"
      << "def memfix_afterWrite : RuntimeState :=\n"
      << "  (compileAndRun memfix_designCert " << edges(true, true) << " #[" << w2 << "] " << dst << ").nextState\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << rd1
      << "] memfix_afterWrite).nextState.flops[0]!) = mk_bv 8 77 := by decide +kernel\n";
  out << "\n-- ...and direct and compiled agree across that whole two-step trace.\n"
      << "example : diffTrace memfix_designCert memfix_residual [0,1,2,3] " << dst << "\n"
      << "            [⟨" << edges(true, true) << ", #[" << w2 << "]⟩,\n"
      << "             ⟨" << edges(true, true) << ", #[" << rd1 << "]⟩] 0 = none := by decide +kernel\n";
  ASSERT_TRUE(out.good());
}

// BYTE-ENABLE and FORWARDING, which the single-lane fixture above does not
// reach. `memory_lowering.cpp` emits `MemWriteBE` once `wensize > 1` and resizes
// the enable to one bit per lane, so a selective write is a different operator,
// not a different argument -- and an untested one until now.
TEST(DesignScanClocks, ByteEnableAndForwardingValueOracle) {
  // 8-bit cells, FOUR 2-bit lanes, and forwarding ON so a same-step read of the
  // written address sees the new data.
  auto g = build_mem_fixture("lgdb_clk_mem_be",
                             /*read_port_clocked=*/true,
                             /*wensize=*/4,
                             /*fwd=*/1);
  DesignScan design;
  try {
    design = scan_design(*g, {});
  } catch (const std::exception& e) {
    GTEST_SKIP() << "fixture refused by the scanner: " << e.what();
  }
  const auto cert = build_certificate(design, {});
  // The POINT of this fixture: a different operator must have been selected.
  bool has_be = false;
  for (const auto& n : cert.nodes) {
    has_be |= n.op.kind == Operation::MemWriteBE;
  }
  ASSERT_TRUE(has_be) << "wensize=4 did not lower to MemWriteBE; the fixture tests nothing";

  const char* path = std::getenv("LHD_LEAN_BE_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_BE_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);
  out << "\n-- scan: " << design.clocks.size() << " clock(s), wensize=4, fwd=1\n";

  auto ordinal_of = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      if (design.inputs[i].name == name) {
        return i;
      }
    }
    ADD_FAILURE() << "no input " << name;
    return 0;
  };
  struct In {
    const char* name;
    int value;
    int width;
  };
  auto inputs = [&](std::initializer_list<In> set) {
    std::map<size_t, std::pair<int, int>> by;
    for (const auto& v : set) {
      by[ordinal_of(v.name)] = {v.value, v.width};
    }
    std::ostringstream o;
    for (size_t k = 0; k < design.inputs.size(); ++k) {
      const auto it = by.find(k);
      const int w = it != by.end() ? it->second.second : static_cast<int>(design.inputs[k].width);
      const int v = it != by.end() ? it->second.first : 0;
      o << (k ? ", " : "") << "mk_bv " << w << " " << v;
    }
    return o.str();
  };
  const auto ord_a = cert.memories.empty() ? 0u : cert.memories[0].clock;
  auto edges = [&](bool a, bool b) {
    std::ostringstream o;
    o << "#[";
    for (size_t c = 0; c < design.clocks.size(); ++c) {
      o << (c ? ", " : "") << ((c == ord_a ? a : b) ? "true" : "false");
    }
    o << "]";
    return o.str();
  };
  // Cell 1 holds 0xFF; a selective write of 0x00 must clear only the enabled
  // lanes. With four 2-bit lanes, enable 0b0011 touches the LOW four bits.
  const char* st = "(⟨#[mk_bv 8 99, mk_bv 8 99], #[fun _ => mk_bv 8 255]⟩ : RuntimeState)";
  auto wr = [&](int en, int data) {
    return inputs({
        {     "we",   en, 4},
        {     "re",    1, 1},
        {  "waddr",    1, 2},
        {  "wdata", data, 8},
        {  "raddr",    1, 2},
        {"romaddr",    0, 2}
    });
  };
  out << "\n-- BYTE ENABLES: four 2-bit lanes over an 8-bit cell holding 0xFF.\n";
  out << "-- all lanes enabled: the whole cell is written.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << wr(0xF, 0) << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 0 := by decide +kernel\n";
  out << "-- NO lane enabled: nothing is written, even with the clock firing.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << wr(0x0, 0) << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 255 := by decide +kernel\n";
  out << "-- the LOW two lanes only (0b0011): the high nibble must survive.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << wr(0x3, 0) << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 240 := by decide +kernel\n";
  out << "-- the HIGH two lanes only (0b1100): the low nibble must survive.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << wr(0xC, 0) << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 15 := by decide +kernel\n";
  out << "-- a selective write leaves OTHER addresses alone.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << wr(0xF, 0) << "] " << st
      << ").nextState.mems[0]! (2 : Int)) = mk_bv 8 255 := by decide +kernel\n";
  out << "\n-- ...and a QUIET clock still writes nothing, whatever the lanes say.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(false, true) << " #[" << wr(0xF, 0) << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 255 := by decide +kernel\n";

  // FORWARDING: fwd=1 means read port 0 sees write port 0's new data on a
  // same-address collision. Contrast with the fwd=0 fixture, where the same
  // step reads the OLD cell.
  out << "\n-- FORWARDING (fwd=1): a same-address read on the WRITING step sees the\n"
      << "-- NEW data. The fwd=0 fixture reads the old cell on that step.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << wr(0xF, 0) << "] " << st
      << ").nextState.flops[0]!) = mk_bv 8 0 := by decide +kernel\n";
  const auto other = inputs({
      {     "we", 0xF, 4},
      {     "re",   1, 1},
      {  "waddr",   1, 2},
      {  "wdata",   0, 8},
      {  "raddr",   2, 2},
      {"romaddr",   0, 2}
  });
  out << "-- a DIFFERENT address is not forwarded: it reads the committed cell.\n"
      << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << other << "] " << st
      << ").nextState.flops[0]!) = mk_bv 8 255 := by decide +kernel\n";

  // PER-LANE REGRESSION. The paired masks above (0b0011 / 0b1100) cannot catch a
  // SWAP of two lanes inside one nibble: both lanes move together, so exchanging
  // them leaves the nibble-level result identical. A value that differs in every
  // 2-bit lane, written over a value that differs in every lane, pins each lane
  // individually.
  //
  //   old 0x6C = 01 10 11 00      new 0xB2 = 10 11 00 10
  //
  // Lane k (k=0 lowest) enabled => bits [2k+1:2k] come from `new`.
  const char* st6c = "(⟨#[mk_bv 8 99, mk_bv 8 99], #[fun _ => mk_bv 8 108]⟩ : RuntimeState)";
  auto wrb2 = [&](int en) {
    return inputs({
        {     "we",   en, 4},
        {     "re",    1, 1},
        {  "waddr",    1, 2},
        {  "wdata", 0xB2, 8},
        {  "raddr",    1, 2},
        {"romaddr",    0, 2}
    });
  };
  out << "\n-- PER-LANE table: 0x6C overwritten by 0xB2, one lane at a time.\n"
      << "-- Every 2-bit lane differs, so a lane swap inside a nibble shows here\n"
      << "-- and cannot show in the 0b0011 / 0b1100 pair above.\n";
  const int old_v = 0x6C, new_v = 0xB2;
  for (int en = 0; en < 16; ++en) {
    int expect = 0;
    for (int lane = 0; lane < 4; ++lane) {
      const int mask = 0x3 << (2 * lane);
      expect |= ((en >> lane) & 1 ? new_v : old_v) & mask;
    }
    out << "example : ((compileAndRun memfix_designCert " << edges(true, true) << " #[" << wrb2(en) << "] " << st6c
        << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 " << expect << " := by decide +kernel\n";
  }

  out << "\n-- direct vs compiled over the byte-enable cases, every tiny address.\n";
  for (int en : {0x0, 0x3, 0xC, 0xF}) {
    out << "example : diffStep memfix_designCert memfix_residual " << edges(true, true) << " #[" << wr(en, 0) << "] " << st
        << " [0,1,2,3] = none := by decide +kernel\n";
  }
  ASSERT_TRUE(out.good());
}

// ---------------------------------------------------------------------------
// IO/clock SIDECAR.
//
// A DesignCert names its inputs by ORDINAL and nothing else, so a caller holding
// an RTL port list cannot build the input array from it. The sidecar is that
// mapping, derived from the SAME owned scan and certificate the emitter formats.
// ---------------------------------------------------------------------------

// Ordinals and GAPS survive, and a port the model never reads is still listed.
TEST(DesignIoMeta, PreservesOrdinalsGapsAndIgnoredPorts) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_io_meta_gaps");
  auto io = lib.create_io("gapfix");
  // `mid` and `tail` are declared and never read: one INTERIOR, one TRAILING.
  // Compacting the list would renumber `c` and misalign every later argument.
  io->add_input("a", 1);
  io->set_bits("a", 8);
  io->add_input("mid", 2);
  io->set_bits("mid", 4);
  io->add_input("c", 3);
  io->set_bits("c", 8);
  io->add_input("tail", 4);
  io->set_bits("tail", 2);
  io->add_output("z", 1);
  io->set_bits("z", 8);
  auto g = io->create_graph();
  auto op = create_typed_node(*g, Ntype_op::Or);
  set_bits(op.create_driver_pin(0), 8);
  g->get_input_pin("a").connect_sink(op.create_sink_pin(0));
  g->get_input_pin("c").connect_sink(op.create_sink_pin(1));
  op.create_driver_pin(0).connect_sink(g->get_output_pin("z"));

  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  const auto meta = build_io_meta(design, cert);

  ASSERT_EQ(meta.inputs.size(), 4u) << "an unread port was dropped from the sidecar";
  std::map<std::string, IoPortMeta> by;
  for (const auto& p : meta.inputs) {
    by[p.name] = p;
  }
  EXPECT_TRUE(by.at("a").used_by_model);
  EXPECT_TRUE(by.at("c").used_by_model);
  EXPECT_FALSE(by.at("mid").used_by_model) << "an interior unused port claims to be read";
  EXPECT_FALSE(by.at("tail").used_by_model);
  // Widths are the DECLARED ones, including for ports the model ignores.
  EXPECT_EQ(by.at("mid").width, 4u);
  EXPECT_EQ(by.at("tail").width, 2u);
  // Ordinals are the RUNTIME index, dense and strictly increasing, and the list
  // is not compacted: every declared port keeps its slot whether or not the
  // model reads it. Dropping `mid` would shift `c` and `tail` down one.
  for (size_t i = 0; i < meta.inputs.size(); ++i) {
    EXPECT_EQ(meta.inputs[i].ordinal, i) << "ordinals are not the runtime index";
  }
  // `c` is read, so arity must reach past it; `tail` is not, so arity need not
  // reach the port COUNT.
  EXPECT_GE(meta.runtime_input_arity, by.at("c").ordinal + 1);
  EXPECT_LE(meta.runtime_input_arity, meta.inputs.size());
  EXPECT_EQ(meta.outputs.size(), 1u);
  EXPECT_EQ(meta.outputs[0].name, "z");
}

// Proof tools name a design's registers through the sidecar: one entry per
// CERTIFICATE flop, in the runtime state order, with the scan's register name.
// An entry out of order would attach a fact about one register to another.
TEST(DesignIoMeta, FlopsAreNamedInRuntimeOrder) {
  const std::vector<ResetFlopSpec> specs{
      {"clk", false, false, 3, false},
      {"clk",  true, false, 5,  true}
  };
  auto g = build_reset_flops("lgdb_io_meta_flops", specs);
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  const auto meta = build_io_meta(design, cert);

  ASSERT_EQ(meta.flops.size(), cert.flops.size());
  ASSERT_EQ(meta.flops.size(), 2u);
  std::map<uint32_t, std::string> raw;
  for (const auto& f : design.flops) {
    raw[f.id] = f.raw_name;
  }
  std::set<std::string> names;
  for (size_t k = 0; k < meta.flops.size(); ++k) {
    EXPECT_EQ(meta.flops[k].ordinal, k) << "flop ordinals are not the runtime index";
    EXPECT_EQ(meta.flops[k].width, cert.flops[k].width);
    EXPECT_EQ(meta.flops[k].name, raw.at(cert.flops[k].origin)) << "a name is attached to the wrong flop";
    EXPECT_FALSE(meta.flops[k].name.empty());
    names.insert(meta.flops[k].name);
  }
  EXPECT_EQ(names.size(), meta.flops.size()) << "two flops share a name";
  const auto json = io_meta_json(meta);
  EXPECT_NE(json.find("\"flops\": ["), std::string::npos);
  EXPECT_NE(json.find(meta.flops[1].name), std::string::npos);
}

// A RESET-ONLY port is referenced through `flopQAsync` and is never an `.input`
// source. Computing arity from inputs alone makes it too small, and
// `checkRuntime` then rejects an array the caller built correctly.
TEST(DesignIoMeta, ArityCountsResetOnlyInputs) {
  const std::vector<ResetFlopSpec> specs{
      {"clk", true, false, 7, false}
  };
  auto g = build_reset_flops("lgdb_io_meta_reset", specs);
  const auto design = scan_design(*g, {});
  const auto cert = build_certificate(design, {});
  const auto meta = build_io_meta(design, cert);

  // `rst` drives only the flop's reset pin; no node reads it.
  const IoPortMeta* rst = nullptr;
  for (const auto& p : meta.inputs) {
    if (p.name == "rst") {
      rst = &p;
    }
  }
  ASSERT_NE(rst, nullptr);
  EXPECT_TRUE(rst->used_by_model) << "a reset-only port was reported as ignored";
  EXPECT_GE(meta.runtime_input_arity, rst->ordinal + 1) << "arity excludes the reset input; checkRuntime would reject a correct array";
}

// An implicitly clocked design still names its domain.
TEST(DesignIoMeta, ImplicitOnlyDesignNamesItsClock) {
  auto f = build_flops("lgdb_io_meta_implicit", {""});
  const auto design = scan_design(*f.g, {});
  const auto cert = build_certificate(design, {});
  const auto meta = build_io_meta(design, cert);
  ASSERT_EQ(meta.clocks.size(), 1u);
  EXPECT_TRUE(meta.clocks[0].implicit);
  EXPECT_EQ(meta.clocks[0].ordinal, 0u);
  EXPECT_FALSE(meta.clocks[0].name.empty());
}

// A FIELD/ESCAPE DECODER, not a JSON document parser.
//
// It finds `"key": "..."` by substring and decodes that one string's escapes. It
// does not validate the document, does not understand nesting, and would not
// notice a structural error elsewhere. That is enough for what it is for --
// proving an escaped byte ROUND TRIPS, where searching for `\u0001` in the text
// only proves something was written -- and the whole-document check is a
// separate gate: `scripts/check_io_sidecar.py` parses a real emitted sidecar
// with a real JSON parser.
std::optional<std::string> json_string_field(std::string_view json, std::string_view key) {
  const std::string pat = "\"" + std::string(key) + "\": \"";
  const auto at = json.find(pat);
  if (at == std::string_view::npos) {
    return std::nullopt;
  }
  std::string out;
  for (size_t i = at + pat.size(); i < json.size(); ++i) {
    const char c = json[i];
    if (c == '"') {
      return out;
    }
    if (c != '\\') {
      out.push_back(c);
      continue;
    }
    if (++i >= json.size()) {
      return std::nullopt;  // truncated escape
    }
    switch (json[i]) {
      case '"' : out.push_back('"'); break;
      case '\\': out.push_back('\\'); break;
      case 'n' : out.push_back('\n'); break;
      case 'r' : out.push_back('\r'); break;
      case 't' : out.push_back('\t'); break;
      case 'u' : {
        if (i + 4 >= json.size()) {
          return std::nullopt;
        }
        const auto hex = std::string(json.substr(i + 1, 4));
        out.push_back(static_cast<char>(std::stoi(hex, nullptr, 16)));
        i += 4;
        break;
      }
      default: return std::nullopt;  // an escape no consumer would accept
    }
  }
  return std::nullopt;  // unterminated string
}

// Control bytes and quotes reach this from RTL names and from `net_key()`'s
// \x01/\x02 sentinels, so escaping is not theoretical. The round trip is what
// matters: a consumer must read back the byte that went in.
TEST(DesignIoMeta, JsonEscapesRoundTripThroughAParser) {
  DesignIoMeta meta;
  meta.top = "a\"b\\c\nd";
  meta.inputs.push_back({std::string("x\x01y"), 0, 1, true});
  meta.clocks.push_back({std::string("\x02"
                                     "111"),
                         0, false});
  const auto json = io_meta_json(meta);

  // No raw control byte survives into the file.
  EXPECT_EQ(json.find('\x01'), std::string::npos);
  EXPECT_EQ(json.find('\x02'), std::string::npos);
  // ...and every value DECODES back to exactly what went in.
  const auto top = json_string_field(json, "top");
  ASSERT_TRUE(top.has_value()) << "`top` did not parse";
  EXPECT_EQ(*top, meta.top) << "quote/backslash/newline did not round trip";
  const auto kind = json_string_field(json, "kind");
  ASSERT_TRUE(kind.has_value());
  EXPECT_EQ(*kind, "lean_design_io") << "the schema discriminator is missing or wrong";
  // The port and clock names are the first `"name"` fields in their arrays.
  const auto pname = json_string_field(json, "name");
  ASSERT_TRUE(pname.has_value());
  EXPECT_EQ(*pname, std::string("x\x01y")) << "a control byte did not round trip";
  const auto clocks_at = json.find("\"clocks\"");
  ASSERT_NE(clocks_at, std::string::npos);
  const auto cname = json_string_field(std::string_view(json).substr(clocks_at), "name");
  ASSERT_TRUE(cname.has_value());
  EXPECT_EQ(*cname, std::string("\x02"
                                "111"))
      << "the net_key sentinel did not round trip";
}

// PUBLICATION FAULTS.
//
// The pair is only useful together, so a failure must leave the PREVIOUS pair
// intact. The first implementation's catch assumed both originals had been
// backed up by the time anything threw, and deleted both targets on the way to
// restoring them -- so a failure in the FIRST backup rename deleted an original
// that had never been moved. Measured on the committed source: original A lost
// and replaced by a directory, original B deleted outright.
//
// Every case below is a distinct point of failure, because the one failure the
// earlier test exercised (a throw during STAGING) happens before any target is
// touched and cannot catch this at all.

// Project-local, never `temp_directory_path()`: /tmp is shared between parallel
// jobs here and is not the configured scratch area.
std::filesystem::path pub_case_dir(std::string_view name) {
  const auto dir = std::filesystem::path(LIVEHD_TEST_RUNTIME_DIR) / "publication" / name;
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  return dir;
}

std::string slurp_or(const std::filesystem::path& p, const char* missing) {
  std::error_code ec;
  if (!std::filesystem::exists(p, ec)) {
    return missing;
  }
  if (!std::filesystem::is_regular_file(p, ec)) {
    return "<NOT-A-FILE>";
  }
  std::ifstream in(p);
  std::ostringstream o;
  o << in.rdbuf();
  return o.str();
}

struct PubPaths {
  std::filesystem::path dir, a, b;
};
PubPaths pub_with_existing_pair(std::string_view name) {
  PubPaths p;
  p.dir = pub_case_dir(name);
  p.a = p.dir / "cert.lean";
  p.b = p.dir / "io.json";
  publish_pair(p.a.string(), [](std::ostream& o) { o << "OLD-CERT"; }, p.b.string(), [](std::ostream& o) { o << "OLD-JSON"; });
  return p;
}
void expect_old_pair_intact(const PubPaths& p, const char* why) {
  EXPECT_EQ(slurp_or(p.a, "<MISSING>"), "OLD-CERT") << why << ": the previous certificate was lost";
  EXPECT_EQ(slurp_or(p.b, "<MISSING>"), "OLD-JSON") << why << ": the previous sidecar was lost";
}
void expect_no_litter(const PubPaths& p) {
  for (const char* suffix : {".tmp", ".bak"}) {
    EXPECT_FALSE(std::filesystem::exists(p.a.string() + suffix)) << p.a.string() << suffix << " left behind";
    EXPECT_FALSE(std::filesystem::exists(p.b.string() + suffix)) << p.b.string() << suffix << " left behind";
  }
}

// A BLOCKED BACKUP PATH is refused before anything is mutated, rather than
// failing halfway. This is the case that lost both originals.
TEST(DesignIoMeta, BlockedBackupAIsRefusedWithoutTouchingTheOriginals) {
  auto p = pub_with_existing_pair("blocked_backup_a");
  std::filesystem::create_directories(p.a.string() + ".bak");
  EXPECT_THROW(publish_pair(p.a.string(), [](std::ostream& o) { o << "NEW-CERT"; }, p.b.string(), [](std::ostream& o) { o << "NEW-JSON"; }), std::exception);
  expect_old_pair_intact(p, "blocked backup A");
  // The collision itself is left alone: it may hold the only copy of something.
  EXPECT_TRUE(std::filesystem::exists(p.a.string() + ".bak"));
}

TEST(DesignIoMeta, BlockedBackupBIsRefusedWithoutTouchingTheOriginals) {
  auto p = pub_with_existing_pair("blocked_backup_b");
  std::filesystem::create_directories(p.b.string() + ".bak");
  EXPECT_THROW(publish_pair(p.a.string(), [](std::ostream& o) { o << "NEW-CERT"; }, p.b.string(), [](std::ostream& o) { o << "NEW-JSON"; }), std::exception);
  expect_old_pair_intact(p, "blocked backup B");
  EXPECT_TRUE(std::filesystem::exists(p.b.string() + ".bak"));
}

// A FINAL RENAME failure -- the staged file vanishes between staging and
// publication -- must roll the pair back. This is the case that genuinely
// exercises the restore path.
TEST(DesignIoMeta, SecondFinalRenameFailureRestoresThePair) {
  auto p = pub_with_existing_pair("final_rename_b");
  EXPECT_THROW(publish_pair(
                   p.a.string(), [](std::ostream& o) { o << "NEW-CERT"; }, p.b.string(),
                   [&](std::ostream& o) {
                     o << "NEW-JSON";
                     // Remove the staged file after writing it, so the
                     // rename that publishes it fails.
                     std::error_code ec;
                     std::filesystem::remove(p.b.string() + ".tmp", ec);
                   }),
               std::exception);
  expect_old_pair_intact(p, "second final rename");
  expect_no_litter(p);
}

TEST(DesignIoMeta, FirstFinalRenameFailureRestoresThePair) {
  auto p = pub_with_existing_pair("final_rename_a");
  EXPECT_THROW(publish_pair(
                   p.a.string(),
                   [&](std::ostream& o) {
                     o << "NEW-CERT";
                     std::error_code ec;
                     std::filesystem::remove(p.a.string() + ".tmp", ec);
                   },
                   p.b.string(), [](std::ostream& o) { o << "NEW-JSON"; }),
               std::exception);
  expect_old_pair_intact(p, "first final rename");
  expect_no_litter(p);
}

// Staging failures, fresh targets, and the success path.
TEST(DesignIoMeta, StagingFailureAndFreshTargetsAndSuccess) {
  auto p = pub_with_existing_pair("staging_and_success");
  EXPECT_THROW(publish_pair(
                   p.a.string(), [](std::ostream& o) { o << "NEW-CERT"; }, p.b.string(), [](std::ostream&) { throw std::runtime_error("sidecar failed"); }),
               std::exception);
  expect_old_pair_intact(p, "staging failure");
  expect_no_litter(p);

  // The same failure against FRESH targets must leave neither file behind.
  const auto c = (p.dir / "fresh.lean").string();
  const auto d = (p.dir / "fresh.json").string();
  EXPECT_THROW(publish_pair(c, [](std::ostream& o) { o << "C"; }, d, [](std::ostream&) { throw std::runtime_error("boom"); }), std::exception);
  EXPECT_FALSE(std::filesystem::exists(c)) << "a half-published pair was left on a fresh target";
  EXPECT_FALSE(std::filesystem::exists(d));

  // ...and a successful publish replaces both and cleans up.
  publish_pair(p.a.string(), [](std::ostream& o) { o << "NEW-CERT"; }, p.b.string(), [](std::ostream& o) { o << "NEW-JSON"; });
  EXPECT_EQ(slurp_or(p.a, "<MISSING>"), "NEW-CERT");
  EXPECT_EQ(slurp_or(p.b, "<MISSING>"), "NEW-JSON");
  expect_no_litter(p);
}

// ---------------------------------------------------------------------------
// The PRODUCTION TRIPLE.
//
// `verified_compiler` mode now publishes three artifacts -- the Lean literal,
// the DCERT4 byte stream and the IO sidecar -- in one `publish_group`. The pair
// controls above still cover `publish_pair`, which is the two-element case and
// keeps its own contract; these run the same five failure shapes over three
// artifacts, and over EVERY slot rather than only the first and last, because
// a middle element is exactly what a hand-unrolled pair implementation gets
// wrong.
//
// None of this is a claim of crash atomicity: `publish_group` is N renames and
// documents that a crash between them leaves some targets new and some old.
// What is checked is the handled paths -- refusal, staging failure, rename
// failure, and success.
// ---------------------------------------------------------------------------
struct TriplePaths {
  std::filesystem::path dir;
  std::vector<std::filesystem::path> files;
};
const char* const kOld3[] = {"OLD-CERT", "OLD-DCERT", "OLD-JSON"};
const char* const kNew3[] = {"NEW-CERT", "NEW-DCERT", "NEW-JSON"};

std::vector<PublishItem> triple_items(const TriplePaths& p, const char* const* text) {
  std::vector<PublishItem> items;
  for (size_t i = 0; i < p.files.size(); ++i) {
    const char* t = text[i];
    items.push_back({p.files[i].string(), [t](std::ostream& o) { o << t; }});
  }
  return items;
}

TriplePaths pub_with_existing_triple(std::string_view name) {
  TriplePaths p;
  p.dir = pub_case_dir(name);
  p.files = {p.dir / "cert.lean", p.dir / "design.dcert", p.dir / "io.json"};
  publish_group(triple_items(p, kOld3));
  return p;
}
void expect_old_triple_intact(const TriplePaths& p, const std::string& why) {
  for (size_t i = 0; i < p.files.size(); ++i) {
    EXPECT_EQ(slurp_or(p.files[i], "<MISSING>"), kOld3[i]) << why << ": " << p.files[i] << " was lost";
  }
}
void expect_no_litter3(const TriplePaths& p) {
  for (const auto& f : p.files) {
    for (const char* suffix : {".tmp", ".bak"}) {
      EXPECT_FALSE(std::filesystem::exists(f.string() + suffix)) << f.string() << suffix << " left behind";
    }
  }
}

TEST(DesignIoMeta, TripleBlockedBackupInAnySlotIsRefusedUntouched) {
  for (size_t slot = 0; slot < 3; ++slot) {
    auto p = pub_with_existing_triple("triple_blocked_" + std::to_string(slot));
    std::filesystem::create_directories(p.files[slot].string() + ".bak");
    EXPECT_THROW(publish_group(triple_items(p, kNew3)), std::exception) << "slot " << slot;
    expect_old_triple_intact(p, "blocked backup slot " + std::to_string(slot));
    // The collision is left alone: it may hold the only copy of something.
    EXPECT_TRUE(std::filesystem::exists(p.files[slot].string() + ".bak"));
  }
}

TEST(DesignIoMeta, TripleFinalRenameFailureInAnySlotRestoresTheTriple) {
  for (size_t slot = 0; slot < 3; ++slot) {
    auto p = pub_with_existing_triple("triple_rename_" + std::to_string(slot));
    auto items = triple_items(p, kNew3);
    const std::string staged = p.files[slot].string() + ".tmp";
    const char* text = kNew3[slot];
    // Remove the staged file after writing it, so ITS publishing rename fails.
    items[slot].emit = [staged, text](std::ostream& o) {
      o << text;
      std::error_code ec;
      std::filesystem::remove(staged, ec);
    };
    EXPECT_THROW(publish_group(items), std::exception) << "slot " << slot;
    expect_old_triple_intact(p, "final rename slot " + std::to_string(slot));
    expect_no_litter3(p);
  }
}

TEST(DesignIoMeta, TripleStagingFailureInAnySlotLeavesThePreviousTriple) {
  for (size_t slot = 0; slot < 3; ++slot) {
    auto p = pub_with_existing_triple("triple_staging_" + std::to_string(slot));
    auto items = triple_items(p, kNew3);
    items[slot].emit = [](std::ostream&) { throw std::runtime_error("emit failed"); };
    EXPECT_THROW(publish_group(items), std::exception) << "slot " << slot;
    expect_old_triple_intact(p, "staging failure slot " + std::to_string(slot));
    expect_no_litter3(p);

    // The same failure against FRESH targets must leave nothing behind.
    TriplePaths fresh;
    fresh.dir = p.dir;
    fresh.files
        = {p.dir / ("f" + std::to_string(slot) + ".lean"), p.dir / ("f" + std::to_string(slot) + ".dcert"), p.dir / ("f" + std::to_string(slot) + ".json")};
    auto fitems = triple_items(fresh, kNew3);
    fitems[slot].emit = [](std::ostream&) { throw std::runtime_error("emit failed"); };
    EXPECT_THROW(publish_group(fitems), std::exception);
    for (const auto& f : fresh.files) {
      EXPECT_FALSE(std::filesystem::exists(f)) << "a partially published triple was left at " << f;
    }
    expect_no_litter3(fresh);
  }
}

// Two artifacts published to the SAME path would back up over each other and
// leave whichever ran second, silently. It is a caller defect and is refused.
TEST(DesignIoMeta, TripleWithADuplicatePathIsRefused) {
  auto p = pub_with_existing_triple("triple_duplicate");
  auto it = triple_items(p, kNew3);
  it[1].path = it[0].path;
  EXPECT_THROW(publish_group(it), std::exception);
  expect_old_triple_intact(p, "duplicate path");
  expect_no_litter3(p);
}

TEST(DesignIoMeta, TripleSuccessReplacesAllThreeAndCleansUp) {
  auto p = pub_with_existing_triple("triple_success");
  publish_group(triple_items(p, kNew3));
  for (size_t i = 0; i < p.files.size(); ++i) {
    EXPECT_EQ(slurp_or(p.files[i], "<MISSING>"), kNew3[i]);
  }
  expect_no_litter3(p);
}

// A serialiser that throws part way through is a STAGING failure like any
// other: the previous triple stays, and nothing is left behind. This is the
// production shape of the destructor defect -- `render_dcert` writing to an
// exception-enabled staged stream.
TEST(DesignIoMeta, TripleSurvivesASerialiserThatThrowsMidStream) {
  auto p = pub_with_existing_triple("triple_mid_stream");
  auto items = triple_items(p, kNew3);
  items[1].emit = [](std::ostream& o) {
    o << "DCERT4\n0\n0\n";  // a plausible prefix, then a failure
    throw std::ios_base::failure("write failed");
  };
  EXPECT_THROW(publish_group(items), std::exception);
  expect_old_triple_intact(p, "serialiser threw mid stream");
  expect_no_litter3(p);
}

// The emitter takes a DesignScan and a CertificateIR -- no graph. Both outlive
// the graph by construction, which is what lets emission happen after the
// graph's lifetime ends.
TEST(DesignIoMeta, EmissionAndMetadataOutliveTheGraph) {
  DesignScan design;
  CertificateIR cert;
  {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_io_meta_lifetime");
    auto io = lib.create_io("lifefix");
    io->add_input("a", 1);
    io->set_bits("a", 8);
    io->add_output("z", 1);
    io->set_bits("z", 8);
    auto g = io->create_graph();
    auto op = create_typed_node(*g, Ntype_op::Or);
    set_bits(op.create_driver_pin(0), 8);
    g->get_input_pin("a").connect_sink(op.create_sink_pin(0));
    op.create_driver_pin(0).connect_sink(g->get_output_pin("z"));
    design = scan_design(*g, {});
    cert = build_certificate(design, {});
    // `g` goes out of scope here.
  }
  const auto meta = build_io_meta(design, cert);
  EXPECT_EQ(meta.top, "lifefix");
  EXPECT_EQ(meta.inputs.size(), 1u);
  std::ostringstream out;
  emit_design_cert(design, cert, out);
  EXPECT_NE(out.str().find("lifefix_designCert"), std::string::npos);
  EXPECT_FALSE(io_meta_json(meta).empty());
}

// RESTORATION FAILURE: the backup is the only remaining copy, so it must be
// kept and reported -- not cleaned up.
//
// This cannot be provoked through `publish_pair`: the window between moving an
// original aside and putting it back is entirely inside one call with no hook in
// it. The decision logic is therefore a function, and this drives it directly.
TEST(DesignIoMeta, FailedRestorationKeepsAndReportsTheBackup) {
  const auto dir = pub_case_dir("restore_failure");
  const auto a = (dir / "cert.lean").string();
  const auto b = (dir / "io.json").string();
  // The state after a failed publish that HAD moved both originals aside and
  // published neither.
  {
    std::ofstream(a + ".bak") << "OLD-CERT";
    std::ofstream(b + ".bak") << "OLD-JSON";
  }
  // Block A's restore with a NON-EMPTY directory: `rename` onto it fails, and
  // `remove` cannot clear it either.
  std::filesystem::create_directories(a);
  {
    std::ofstream(std::filesystem::path(a) / "blocker") << "x";
  }

  const auto stranded = detail::rollback_pair(a, b,
                                              /*moved_a=*/true,
                                              /*moved_b=*/true,
                                              /*put_a=*/false,
                                              /*put_b=*/false);
  EXPECT_NE(stranded.find(a + ".bak"), std::string::npos) << "a backup that could not be restored was not reported";
  EXPECT_TRUE(std::filesystem::exists(a + ".bak")) << "the ONLY remaining copy of the previous artifact was deleted";
  {
    std::ifstream in(a + ".bak");
    std::ostringstream o;
    o << in.rdbuf();
    EXPECT_EQ(o.str(), "OLD-CERT") << "the retained backup is not the original content";
  }
  // B's restore succeeded, so B is back and its backup is gone.
  EXPECT_TRUE(std::filesystem::exists(b));
  EXPECT_FALSE(std::filesystem::exists(b + ".bak"));
  EXPECT_EQ(stranded.find(b + ".bak"), std::string::npos);
}

// A certificate whose reset ordinal is referenced ONLY through `flopQAsync`.
//
// This is built by hand: it is NOT claimed that the scanner emits one.
// `build_certificate` sets `reset_pin` via `dep(*f.reset, 1)`, which also
// creates an Input source, so a scanned certificate has both. The point is that
// a certificate with only the `flopQAsync` reference is well formed, and an
// arity computed from `.input` sources alone is too small for it.
TEST(DesignIoMeta, ArityFromAResetOrdinalWithNoInputSource) {
  DesignScan design;
  CertificateIR cert;
  design.name = "resetonly";
  design.inputs.push_back({"d", 0, 8, std::nullopt});
  design.inputs.push_back({"rst", 1, 1, std::nullopt});
  design.clocks.push_back({"\x01implicit", "clock", true, true});
  // The ONLY source: a flop Q whose async reset names ordinal 1. No `.input`
  // source mentions ordinal 1 at all.
  Source q;
  q.id = 0;
  q.kind = SourceKind::Flop;
  q.width = 8;
  q.ordinal = 0;
  q.async_reset = true;
  q.reset_input = 1;
  cert.sources.push_back(q);

  const auto meta = build_io_meta(design, cert);
  EXPECT_EQ(meta.runtime_input_arity, 2u) << "arity ignored a reset ordinal reachable only through flopQAsync";
  ASSERT_EQ(meta.inputs.size(), 2u);
  EXPECT_TRUE(meta.inputs[1].used_by_model) << "the reset-only ordinal was reported as ignored";
}

// WRITE-PORT COLLISION ORDERING, from the real scanner.
//
// Every memory fixture so far has ONE write port, so the `fwd` matrix -- whose
// bit (r * n_writes + w) says "read r sees write w's new data" -- was only ever
// exercised in its 1x1 case. Two writes and two reads is the smallest shape
// where two things become observable:
//
//   * what happens when both writes hit the SAME address in one step. The
//     chain applies writes in ordinal order, so the LATER port wins;
//   * that each read has its OWN forwarding row, so two reads of the same
//     address can legitimately disagree.
//
// `fwd = 0b0110` is chosen to make the second one visible: read 0 is forwarded
// write 1 only, read 1 is forwarded write 0 only.
// PER-READ FORWARDING ROWS, EXECUTED.  Two ASYNCHRONOUS read ports over one
// array and one write port, with `fwd = 0b10`: read 1's row forwards write 0,
// read 0's row does not.
//
// This is the case a whole-cell forwarding flag cannot express.  `fwd_nonzero`
// would say "this memory forwards" and give both ports the same value; the
// certificate chains `fwd_rows[r]`'s writes into the image port r reads, so the
// two ports must DISAGREE on the writing step.  Nothing structural can show
// that -- both ports lower to a `MemRead` either way -- so it is decided here,
// on values.
TEST(DesignScanClocks, PerReadRowForwardingValueOracle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_mem_rowfwd");
  auto io = lib.create_io("rowfix");
  uint32_t pid = 1;
  for (const char* n : {"clk", "we", "re0", "re1"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 1);
  }
  for (const char* n : {"wa", "ra0", "ra1"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 2);
  }
  io->add_input("wd", pid++);
  io->set_bits("wd", 8);
  io->add_output("rd0", 1);
  io->set_bits("rd0", 8);
  io->add_output("rd1", 2);
  io->set_bits("rd1", 8);
  auto g = io->create_graph();
  auto mem = create_proven_memory(*g);
  const auto mstride = static_cast<uint32_t>(Ntype::Memory_port_stride);
  auto sink = [&](std::string_view n, uint32_t port) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + port * mstride); };
  auto konst
      = [&](std::string_view n, int64_t v, uint32_t port = 0) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(sink(n, port)); };
  konst("bits", 8);
  konst("size", 4);
  konst("type", 0);  // ASYNCHRONOUS reads (type 0; type 2 is a combinational array)
  konst("wensize", 1);
  konst("posclk", 1);
  // fwd bit (r * n_writes + w) with ONE write port: bit 0 = read 0, bit 1 =
  // read 1. 0b10 forwards write 0 to read 1 ONLY.
  konst("fwd", 0b10);
  konst("rdport", 0, 0);
  konst("rdport", 1, 1);
  konst("rdport", 1, 2);
  g->get_input_pin("wa").connect_sink(sink("addr", 0));
  g->get_input_pin("wd").connect_sink(sink("din", 0));
  g->get_input_pin("we").connect_sink(sink("enable", 0));
  g->get_input_pin("clk").connect_sink(sink("clock_pin", 0));
  const char* raddr[] = {"ra0", "ra1"};
  const char* ren[] = {"re0", "re1"};
  for (uint32_t r = 0; r < 2; ++r) {
    g->get_input_pin(raddr[r]).connect_sink(sink("addr", 1 + r));
    g->get_input_pin(ren[r]).connect_sink(sink("enable", 1 + r));
    set_bits(mem.create_driver_pin(1 + r), 8);
    mem.create_driver_pin(1 + r).connect_sink(g->get_output_pin(r == 0 ? "rd0" : "rd1"));
  }

  DesignScan design;
  try {
    design = scan_design(*g, {});
  } catch (const std::exception& e) {
    GTEST_SKIP() << "fixture refused by the scanner: " << e.what();
  }
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.memories.size(), 1u) << "one array, one state identity";
  size_t reads = 0, images = 0;
  for (const auto& n : cert.nodes) {
    reads += n.op.kind == Operation::MemRead;
  }
  for (const auto& src : cert.sources) {
    images += src.kind == SourceKind::MemImage;
  }
  ASSERT_EQ(reads, 2u) << "each read port lowers to its own MemRead";
  ASSERT_EQ(images, 1u) << "both ports read ONE image";
  ASSERT_TRUE(cert.flops.empty()) << "asynchronous reads are values, not registers";

  // The sidecar names the array, at its certificate ordinal, with its shape.
  const auto meta = build_io_meta(design, cert);
  ASSERT_EQ(meta.memories.size(), 1u) << "the sidecar lists every certificate memory";
  EXPECT_EQ(meta.memories[0].ordinal, 0u);
  EXPECT_EQ(meta.memories[0].aw, cert.memories[0].addr_w);
  EXPECT_EQ(meta.memories[0].dw, cert.memories[0].data_w);
  EXPECT_GT(meta.memories[0].depth, 0u);
  EXPECT_FALSE(meta.memories[0].name.empty());
  EXPECT_FALSE(meta.memories[0].inst.empty());
  EXPECT_NE(io_meta_json(meta).find("\"memories\": ["), std::string::npos);

  const char* path = std::getenv("LHD_LEAN_ROW_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_ROW_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);

  auto ordinal_of = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      if (design.inputs[i].name == name) {
        return i;
      }
    }
    ADD_FAILURE() << "no input " << name;
    return 0;
  };
  struct In {
    const char* name;
    int value;
  };
  auto inputs = [&](std::initializer_list<In> set) {
    std::map<size_t, int> by;
    for (const auto& v : set) {
      by[ordinal_of(v.name)] = v.value;
    }
    std::ostringstream o;
    for (size_t k = 0; k < design.inputs.size(); ++k) {
      const auto it = by.find(k);
      o << (k ? ", " : "") << "mk_bv " << design.inputs[k].width << " " << (it != by.end() ? it->second : 0);
    }
    return o.str();
  };
  // `design.outputs` is sorted by name, so rd0 is output 0 and rd1 output 1.
  ASSERT_EQ(design.outputs.size(), 2u);
  ASSERT_EQ(design.outputs[0].name, "rd0");
  ASSERT_EQ(design.outputs[1].name, "rd1");
  const std::string fire = "#[true]";
  const std::string quiet = "#[false]";
  // Distinguishable cells, so a read from the wrong address shows.
  const char* st
      = "(⟨#[], #[fun a => if a = 0 then mk_bv 8 11 else if a = 1 then mk_bv 8 22 "
        "else if a = 2 then mk_bv 8 33 else mk_bv 8 44]⟩ : RuntimeState)";
  // Write 77 to address 1; BOTH ports read address 1 on that same step.
  const auto writing = inputs({
      { "we",  1},
      { "wa",  1},
      { "wd", 77},
      {"re0",  1},
      {"re1",  1},
      {"ra0",  1},
      {"ra1",  1}
  });
  const auto quietw = inputs({
      { "we",  0},
      { "wa",  1},
      { "wd", 77},
      {"re0",  1},
      {"re1",  1},
      {"ra0",  1},
      {"ra1",  1}
  });
  const auto elsewhere = inputs({
      { "we",  1},
      { "wa",  1},
      { "wd", 77},
      {"re0",  1},
      {"re1",  1},
      {"ra0",  2},
      {"ra1",  2}
  });
  auto run = [&](const std::string& edges, const std::string& in) {
    return "(compileAndRun rowfix_designCert " + edges + " #[" + in + "] " + std::string(st) + ")";
  };
  out << "\n-- PER-READ FORWARDING ROWS. fwd = 0b10 over one write port: read 1\n"
      << "-- forwards write 0, read 0 does not. On the WRITING step the two ports\n"
      << "-- must disagree -- a whole-cell forwarding flag would make them agree.\n";
  out << "example : " << run(fire, writing) << ".outputs[0]! = mk_bv 8 22 := by decide +kernel\n";
  out << "example : " << run(fire, writing) << ".outputs[1]! = mk_bv 8 77 := by decide +kernel\n";
  out << "\n-- A DISABLED write forwards nothing: both ports read the committed cell.\n";
  out << "example : " << run(fire, quietw) << ".outputs[0]! = mk_bv 8 22 := by decide +kernel\n";
  out << "example : " << run(fire, quietw) << ".outputs[1]! = mk_bv 8 22 := by decide +kernel\n";
  out << "\n-- A DIFFERENT address is not forwarded even on the forwarding port.\n";
  out << "example : " << run(fire, elsewhere) << ".outputs[0]! = mk_bv 8 33 := by decide +kernel\n";
  out << "example : " << run(fire, elsewhere) << ".outputs[1]! = mk_bv 8 33 := by decide +kernel\n";
  out << "\n-- CLOCKED NEXT STATE: the write commits on the edge...\n";
  out << "example : " << run(fire, writing) << ".nextState.mems[0]! (1 : Int) = mk_bv 8 77 := by decide +kernel\n";
  out << "-- ...and an untouched address is preserved.\n";
  out << "example : " << run(fire, writing) << ".nextState.mems[0]! (2 : Int) = mk_bv 8 33 := by decide +kernel\n";
  out << "-- A QUIET clock commits nothing, however the write port is driven.\n";
  out << "example : " << run(quiet, writing) << ".nextState.mems[0]! (1 : Int) = mk_bv 8 22 := by decide +kernel\n";
  out << "-- A DISABLED write commits nothing even on a firing edge.\n";
  out << "example : " << run(fire, quietw) << ".nextState.mems[0]! (1 : Int) = mk_bv 8 22 := by decide +kernel\n";
}

TEST(DesignScanClocks, TwoWriteTwoReadCollisionValueOracle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_mem_collide");
  auto io = lib.create_io("colfix");
  uint32_t pid = 1;
  for (const char* n : {"clk", "we0", "we1", "re0", "re1"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 1);
  }
  for (const char* n : {"wa0", "wa1", "ra0", "ra1"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 2);
  }
  for (const char* n : {"wd0", "wd1"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 8);
  }
  io->add_output("rd0", 1);
  io->set_bits("rd0", 8);
  io->add_output("rd1", 2);
  io->set_bits("rd1", 8);
  auto g = io->create_graph();
  auto mem = create_proven_memory(*g);
  const auto mstride = static_cast<uint32_t>(Ntype::Memory_port_stride);
  auto sink = [&](std::string_view n, uint32_t port) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + port * mstride); };
  auto konst
      = [&](std::string_view n, int64_t v, uint32_t port = 0) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(sink(n, port)); };
  konst("bits", 8);
  konst("size", 4);
  konst("type", 1);  // synchronous reads
  konst("wensize", 1);
  konst("posclk", 1);
  // fwd bit (r * n_writes + w): read 0 <- write 1, read 1 <- write 0.
  konst("fwd", 0b0110);
  // ports 0,1 = writes; ports 2,3 = synchronous reads.
  konst("rdport", 0, 0);
  konst("rdport", 0, 1);
  konst("rdport", 1, 2);
  konst("rdport", 1, 3);
  const char* waddr[] = {"wa0", "wa1"};
  const char* wdata[] = {"wd0", "wd1"};
  const char* wen[] = {"we0", "we1"};
  for (uint32_t w = 0; w < 2; ++w) {
    g->get_input_pin(waddr[w]).connect_sink(sink("addr", w));
    g->get_input_pin(wdata[w]).connect_sink(sink("din", w));
    g->get_input_pin(wen[w]).connect_sink(sink("enable", w));
    g->get_input_pin("clk").connect_sink(sink("clock_pin", w));
  }
  const char* raddr[] = {"ra0", "ra1"};
  const char* ren[] = {"re0", "re1"};
  for (uint32_t r = 0; r < 2; ++r) {
    g->get_input_pin(raddr[r]).connect_sink(sink("addr", 2 + r));
    g->get_input_pin(ren[r]).connect_sink(sink("enable", 2 + r));
    g->get_input_pin("clk").connect_sink(sink("clock_pin", 2 + r));
    mem.create_driver_pin(2 + r).connect_sink(g->get_output_pin(r == 0 ? "rd0" : "rd1"));
    set_bits(mem.create_driver_pin(2 + r), 8);
  }

  DesignScan design;
  try {
    design = scan_design(*g, {});
  } catch (const std::exception& e) {
    GTEST_SKIP() << "fixture refused by the scanner: " << e.what();
  }
  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.memories.size(), 1u);
  // TWO synthetic read registers. If the scan produced one, the per-read
  // forwarding rows below would be testing a single shared value.
  ASSERT_EQ(cert.flops.size(), 2u) << "expected one read register per synchronous read port";

  const char* path = std::getenv("LHD_LEAN_COLLIDE_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_COLLIDE_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);

  auto ordinal_of = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      if (design.inputs[i].name == name) {
        return i;
      }
    }
    ADD_FAILURE() << "no input " << name;
    return 0;
  };
  struct In {
    const char* name;
    int value;
  };
  auto inputs = [&](std::initializer_list<In> set) {
    std::map<size_t, int> by;
    for (const auto& v : set) {
      by[ordinal_of(v.name)] = v.value;
    }
    std::ostringstream o;
    for (size_t k = 0; k < design.inputs.size(); ++k) {
      const auto it = by.find(k);
      o << (k ? ", " : "") << "mk_bv " << design.inputs[k].width << " " << (it != by.end() ? it->second : 0);
    }
    return o.str();
  };
  const std::string fire = "#[true]";
  const std::string quiet = "#[false]";
  // Distinguishable cells, so a read from the wrong address shows.
  const char* st
      = "(⟨#[mk_bv 8 99, mk_bv 8 99], "
        "#[fun a => if a = 0 then mk_bv 8 11 else if a = 1 then mk_bv 8 22 "
        "else if a = 2 then mk_bv 8 33 else mk_bv 8 44]⟩ : RuntimeState)";

  out << "\n-- COLLISION: both writes target address 1 in one step.\n"
      << "-- The chain applies writes in ORDINAL order, so write 1 (the later\n"
      << "-- port) wins. If ordering were reversed the cell would read 55.\n";
  const auto both = inputs({
      {"we0",  1},
      {"we1",  1},
      {"wa0",  1},
      {"wa1",  1},
      {"wd0", 55},
      {"wd1", 77},
      {"re0",  1},
      {"re1",  1},
      {"ra0",  1},
      {"ra1",  1}
  });
  out << "example : ((compileAndRun colfix_designCert " << fire << " #[" << both << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 77 := by decide +kernel\n";
  out << "-- only the LOWER-priority write enabled: its value stands.\n";
  const auto only0 = inputs({
      {"we0",  1},
      {"we1",  0},
      {"wa0",  1},
      {"wa1",  1},
      {"wd0", 55},
      {"wd1", 77},
      {"re0",  1},
      {"re1",  1},
      {"ra0",  1},
      {"ra1",  1}
  });
  out << "example : ((compileAndRun colfix_designCert " << fire << " #[" << only0 << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 55 := by decide +kernel\n";
  out << "-- DIFFERENT addresses: both land, neither overwrites the other.\n";
  const auto split = inputs({
      {"we0",  1},
      {"we1",  1},
      {"wa0",  0},
      {"wa1",  2},
      {"wd0", 55},
      {"wd1", 77},
      {"re0",  1},
      {"re1",  1},
      {"ra0",  0},
      {"ra1",  2}
  });
  for (int a = 0; a < 4; ++a) {
    const int want = a == 0 ? 55 : (a == 2 ? 77 : (a == 1 ? 22 : 44));
    out << "example : ((compileAndRun colfix_designCert " << fire << " #[" << split << "] " << st << ").nextState.mems[0]! (" << a << " : Int)) = mk_bv 8 "
        << want << " := by decide +kernel\n";
  }

  out << "\n-- PER-READ FORWARDING ROWS. fwd = 0b0110: read 0 sees write 1 only,\n"
      << "-- read 1 sees write 0 only. Both read address 1, where both writes\n"
      << "-- land -- so the two reads must DISAGREE, and a single shared row\n"
      << "-- would make them equal.\n"
      << "example : ((compileAndRun colfix_designCert " << fire << " #[" << both << "] " << st << ").nextState.flops[0]!) = mk_bv 8 77 := by decide +kernel\n"
      << "example : ((compileAndRun colfix_designCert " << fire << " #[" << both << "] " << st << ").nextState.flops[1]!) = mk_bv 8 55 := by decide +kernel\n";

  out << "\n-- A QUIET clock commits nothing, whichever writes are enabled.\n";
  for (int a = 0; a < 4; ++a) {
    const int want = a == 0 ? 11 : (a == 1 ? 22 : (a == 2 ? 33 : 44));
    out << "example : ((compileAndRun colfix_designCert " << quiet << " #[" << both << "] " << st << ").nextState.mems[0]! (" << a << " : Int)) = mk_bv 8 "
        << want << " := by decide +kernel\n";
  }

  out << "\n-- direct vs compiled over the collision cases, every tiny address.\n";
  for (const auto& in : {both, only0, split}) {
    for (const auto& e : {fire, quiet}) {
      out << "example : diffStep colfix_designCert colfix_residual " << e << " #[" << in << "] " << st << " [0,1,2,3] = none := by decide +kernel\n";
    }
  }
  ASSERT_TRUE(out.good());
}

// ARBITRARY-WIDTH FORWARDING.  The matrix is reads x writes, so port counts
// multiply: this memory's 2 reads and 32 writes need 64 cells, two past the 62
// the old i64 window allowed, and the design it stands in for (a 128-write-port
// memory) needs 256.  Those were refused outright with "the `fwd` matrix needs
// N bits (reads x writes), which does not fit".
//
// A WIDE MATRIX IS NOT ENOUGH ON ITS OWN.  A 256-bit matrix whose value is zero
// exercises no high bit at all -- every read would be read-first and the test
// would pass against a reader that silently truncates.  So the matrix here has
// its HIGHEST cell set (bit 63: read 1 <- write 31), which no 62-bit window can
// even represent, and the two read rows are DIFFERENT, so a reader that shared
// one row between reads would make the two registers agree.
TEST(DesignScanClocks, WideMatrixHighBitForwardingValueOracle) {
  constexpr uint32_t kWrites = 32;  // 2 reads x 32 writes = 64 cells
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_clk_mem_wide");
  auto io = lib.create_io("widefwd");
  uint32_t pid = 1;
  for (const char* n : {"clk", "we0", "weN", "re0", "re1"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 1);
  }
  for (const char* n : {"wa0", "waN", "ra0", "ra1"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 2);
  }
  for (const char* n : {"wd0", "wdN"}) {
    io->add_input(n, pid++);
    io->set_bits(n, 8);
  }
  io->add_output("rd0", 1);
  io->set_bits("rd0", 8);
  io->add_output("rd1", 2);
  io->set_bits("rd1", 8);
  auto g = io->create_graph();
  auto mem = create_proven_memory(*g);
  const auto mstride = static_cast<uint32_t>(Ntype::Memory_port_stride);
  auto sink = [&](std::string_view n, uint32_t port) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + port * mstride); };
  auto konst
      = [&](std::string_view n, int64_t v, uint32_t port = 0) { livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(sink(n, port)); };
  konst("bits", 8);
  konst("size", 4);
  konst("type", 1);  // synchronous reads
  konst("wensize", 1);
  konst("posclk", 1);

  // The matrix, MSB first: bit 63 (read 1 <- write 31) and bit 0 (read 0 <-
  // write 0).  `from_binary` because the value is 2^63 + 1, which is not an
  // int64 at all -- the representation this test exists for.
  std::string bits(kWrites * 2, '0');
  bits[0] = '1';                // bit 63, the HIGHEST cell
  bits[kWrites * 2 - 1] = '1';  // bit 0
  livehd::graph_util::create_const(*g, *Dlop::from_binary(bits, true)).connect_sink(sink("fwd", 0));

  // ports 0..kWrites-1 = writes; the last two = synchronous reads.
  for (uint32_t w = 0; w < kWrites; ++w) {
    konst("rdport", 0, w);
    g->get_input_pin("clk").connect_sink(sink("clock_pin", w));
    if (w == 0 || w == kWrites - 1) {
      const char* a = w == 0 ? "wa0" : "waN";
      const char* d = w == 0 ? "wd0" : "wdN";
      const char* e = w == 0 ? "we0" : "weN";
      g->get_input_pin(a).connect_sink(sink("addr", w));
      g->get_input_pin(d).connect_sink(sink("din", w));
      g->get_input_pin(e).connect_sink(sink("enable", w));
    } else {
      // The middle writes are HELD OFF so the expectations stay crisp: they
      // sit in the committed chain but commit nothing.
      konst("addr", 3, w);
      konst("din", 0, w);
      konst("enable", 0, w);
    }
  }
  const char* raddr[] = {"ra0", "ra1"};
  const char* ren[] = {"re0", "re1"};
  for (uint32_t r = 0; r < 2; ++r) {
    const uint32_t port = kWrites + r;
    konst("rdport", 1, port);
    g->get_input_pin(raddr[r]).connect_sink(sink("addr", port));
    g->get_input_pin(ren[r]).connect_sink(sink("enable", port));
    g->get_input_pin("clk").connect_sink(sink("clock_pin", port));
    mem.create_driver_pin(port).connect_sink(g->get_output_pin(r == 0 ? "rd0" : "rd1"));
    set_bits(mem.create_driver_pin(port), 8);
  }

  DesignScan design;
  try {
    design = scan_design(*g, {});
  } catch (const std::exception& e) {
    FAIL() << "the scanner refused a 64-cell forwarding matrix: " << e.what();
  }
  // THE REGRESSION, checked directly on the scan: the high cell survived and
  // the two rows differ.
  ASSERT_EQ(design.memories.size(), 1u);
  const auto& m = design.memories.begin()->second;
  ASSERT_EQ(m.fwd_rows.size(), 2u) << "one row per read port";
  ASSERT_EQ(m.fwd_rows[0].size(), kWrites);
  EXPECT_TRUE(m.fwd_rows[1][kWrites - 1]) << "the HIGHEST cell (bit 63) was lost";
  EXPECT_TRUE(m.fwd_rows[0][0]);
  EXPECT_FALSE(m.fwd_rows[0][kWrites - 1]) << "read 0 must not inherit read 1's row";
  EXPECT_FALSE(m.fwd_rows[1][0]) << "read 1 must not inherit read 0's row";

  const auto cert = build_certificate(design, {});
  ASSERT_EQ(cert.memories.size(), 1u);
  ASSERT_EQ(cert.flops.size(), 2u) << "expected one read register per synchronous read port";

  const char* path = std::getenv("LHD_LEAN_WIDE_COLLIDE_FIXTURE");
  if (path == nullptr) {
    GTEST_SKIP() << "set LHD_LEAN_WIDE_COLLIDE_FIXTURE to emit the Lean oracle";
  }
  std::ofstream out(path);
  emit_design_cert(design, cert, out);

  auto ordinal_of = [&](std::string_view name) -> size_t {
    for (size_t i = 0; i < design.inputs.size(); ++i) {
      if (design.inputs[i].name == name) {
        return i;
      }
    }
    ADD_FAILURE() << "no input " << name;
    return 0;
  };
  struct In {
    const char* name;
    int value;
  };
  auto inputs = [&](std::initializer_list<In> set) {
    std::map<size_t, int> by;
    for (const auto& v : set) {
      by[ordinal_of(v.name)] = v.value;
    }
    std::ostringstream o;
    for (size_t k = 0; k < design.inputs.size(); ++k) {
      const auto it = by.find(k);
      o << (k ? ", " : "") << "mk_bv " << design.inputs[k].width << " " << (it != by.end() ? it->second : 0);
    }
    return o.str();
  };
  const std::string fire = "#[true]";
  const std::string quiet = "#[false]";
  const char* st
      = "(⟨#[mk_bv 8 99, mk_bv 8 99], "
        "#[fun a => if a = 0 then mk_bv 8 11 else if a = 1 then mk_bv 8 22 "
        "else if a = 2 then mk_bv 8 33 else mk_bv 8 44]⟩ : RuntimeState)";
  // Both writes hit address 1; both reads read address 1.
  const auto both = inputs({
      {"we0",  1},
      {"weN",  1},
      {"wa0",  1},
      {"waN",  1},
      {"wd0", 55},
      {"wdN", 77},
      {"re0",  1},
      {"re1",  1},
      {"ra0",  1},
      {"ra1",  1}
  });

  out << "\n-- WIDE MATRIX, HIGH CELL SET. 2 reads x 32 writes = 64 cells, two\n"
      << "-- past the 62 the i64 window allowed. fwd = 2^63 + 1: read 1 <- write\n"
      << "-- 31 (the HIGHEST cell) and read 0 <- write 0.\n"
      << "-- The rows DIFFER, so the two read registers must disagree: 55 is\n"
      << "-- write 0's datum and 77 is write 31's. A reader that truncated the\n"
      << "-- matrix, or shared one row between reads, cannot produce this pair.\n";
  out << "example : ((compileAndRun widefwd_designCert " << fire << " #[" << both << "] " << st << ").nextState.flops[0]!) = mk_bv 8 55 := by decide +kernel\n";
  out << "example : ((compileAndRun widefwd_designCert " << fire << " #[" << both << "] " << st << ").nextState.flops[1]!) = mk_bv 8 77 := by decide +kernel\n";
  out << "-- the LATER write still wins the committed image.\n";
  out << "example : ((compileAndRun widefwd_designCert " << fire << " #[" << both << "] " << st
      << ").nextState.mems[0]! (1 : Int)) = mk_bv 8 77 := by decide +kernel\n";
  out << "-- the held-off middle writes commit nothing: address 3 is untouched.\n";
  out << "example : ((compileAndRun widefwd_designCert " << fire << " #[" << both << "] " << st
      << ").nextState.mems[0]! (3 : Int)) = mk_bv 8 44 := by decide +kernel\n";
  out << "-- a QUIET clock commits nothing.\n";
  for (int a = 0; a < 4; ++a) {
    const int want = a == 0 ? 11 : (a == 1 ? 22 : (a == 2 ? 33 : 44));
    out << "example : ((compileAndRun widefwd_designCert " << quiet << " #[" << both << "] " << st << ").nextState.mems[0]! (" << a << " : Int)) = mk_bv 8 "
        << want << " := by decide +kernel\n";
  }
  out << "\n-- direct vs compiled, every tiny address.\n";
  for (const auto& e : {fire, quiet}) {
    out << "example : diffStep widefwd_designCert widefwd_residual " << e << " #[" << both << "] " << st << " [0,1,2,3] = none := by decide +kernel\n";
  }
  ASSERT_TRUE(out.good());
}

// ---------------------------------------------------------------------------
// MEMORY PORT DEPENDENCIES.
//
// The scan used to expand every node by its input edges and cut only flops, so
// a Memory became ONE combinational vertex joining all of its inputs to all of
// its outputs. That reports `read dout -> ... -> WRITE address` as a cycle. It
// is not one: a write port samples its address AT THE EDGE, so the path is
// feedback through the array, like `always @(posedge clk) r <= f(r)`.
//
// Dependencies now come from `Memory_deps`, asked per READ PORT and unioned
// over all of them, with `writes = true` so that FORWARDED write cones -- which
// `memory_lowering` really does build into a read's value -- stay visible.
namespace {
struct MemFix {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class mem;
};

// One write port (0) and `reads` async-or-sync read ports (1..reads) over a
// 4-entry x 8-bit array. `fwd` is the forwarding matrix the certificate reads.
MemFix build_mem(hhds::GraphLibrary& lib, const std::string& mod, bool sync_read, int fwd, int reads = 1) {
  auto io = lib.create_io(mod);
  int p = 0;
  for (const char* n : {"clk", "we"}) {
    io->add_input(n, p++);
    io->set_bits(n, 1);
    io->set_unsign(n, true);
  }
  io->add_input("wa", p++);
  io->set_bits("wa", 2);
  io->set_unsign("wa", true);
  for (int r = 0; r < reads; ++r) {
    const auto n = "ra" + std::to_string(r);
    io->add_input(n, p++);
    io->set_bits(n, 2);
    io->set_unsign(n, true);
  }
  io->add_input("din", p++);
  io->set_bits("din", 8);
  io->set_unsign("din", true);
  for (int r = 0; r < reads; ++r) {
    const auto n = "dout" + std::to_string(r);
    io->add_output(n, p++);
    io->set_bits(n, 8);
    io->set_unsign(n, true);
  }

  MemFix f;
  f.g = io->create_graph();
  auto* g = f.g.get();
  f.mem = create_proven_memory(*g);
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  auto konst = [&](int64_t v) { return livehd::graph_util::create_const(*g, *Dlop::create_integer(v)); };
  auto global = [&](const char* name, int64_t v) { konst(v).connect_sink(f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name))); };
  global("bits", 8);
  global("size", 4);
  global("fwd", fwd);
  global("wensize", 1);
  global("posclk", 1);
  global("type", sync_read ? 1 : 0);
  auto port = [&](int idx, const char* name, const hhds::Pin_class& drv) {
    drv.connect_sink(f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name) + idx * stride));
  };
  // write port 0
  port(0, "addr", g->get_input_pin("wa"));
  port(0, "din", g->get_input_pin("din"));
  port(0, "enable", g->get_input_pin("we"));
  port(0, "clock_pin", g->get_input_pin("clk"));
  port(0, "rdport", konst(0));
  // read ports 1..reads
  for (int r = 0; r < reads; ++r) {
    port(1 + r, "addr", g->get_input_pin("ra" + std::to_string(r)));
    port(1 + r, "enable", konst(1));
    port(1 + r, "clock_pin", g->get_input_pin("clk"));
    port(1 + r, "rdport", konst(1));
    // dout pid follows the cgen convention: (write ports) + (read index).
    auto dout = f.mem.create_driver_pin(1 + r);
    set_bits(dout, 8);
    livehd::graph_util::set_unsign(dout);
    dout.connect_sink(g->get_output_pin("dout" + std::to_string(r)));
  }
  return f;
}

// Route the read output back into a chosen memory sink through pure
// combinational logic (an Or with a constant, so nothing folds it away).
void feed_back(MemFix& f, const char* sink_name, int port_idx, int from_read = 0) {
  auto* g = f.g.get();
  auto dout = f.mem.create_driver_pin(1 + from_read);
  auto orn = create_typed_node(*g, Ntype_op::Or);
  dout.connect_sink(orn.create_sink_pin(0));
  livehd::graph_util::create_const(*g, *Dlop::create_integer(0)).connect_sink(orn.create_sink_pin(1));
  auto oq = orn.create_driver_pin(0);
  set_bits(oq, 2);
  livehd::graph_util::set_unsign(oq);
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  auto sink = f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, sink_name) + port_idx * stride);
  sink.del_sink();
  oq.connect_sink(sink);
}

// Re-pin an already built fixture as a MIXED-read-timing memory: the cell-global
// `type` becomes the mixed sentinel and the read ports carry DISAGREEING
// `rdport` values. No RTL route produces this today -- the reader's script runs
// `memory -nomap -nordff`, so a synchronous read port is never formed and the
// cell type is never 3 -- so the graph has to be written by hand. That is the
// only way to reach the per-port code at all, and leaving it unreached is how a
// fail-closed path rots into one that fails open.
void make_mixed_read(MemFix& f, const std::vector<int64_t>& rdport_by_read) {
  auto* g = f.g.get();
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  auto repin = [&](const char* name, int port_idx, int64_t v) {
    auto sink = f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name) + port_idx * stride);
    sink.del_sink();
    livehd::graph_util::create_const(*g, *Dlop::create_integer(v)).connect_sink(sink);
  };
  repin("type", 0, Ntype::Memory_type_mixed);
  for (size_t r = 0; r < rdport_by_read.size(); ++r) {
    repin("rdport", static_cast<int>(1 + r), rdport_by_read[r]);
  }
}

// The WHOLE chain, not just the scan: `build_certificate` ends in
// `index_certificate`, which refuses any node whose dependency was not declared
// earlier. A scan that accepts a graph but schedules it in an order the
// certificate cannot express has to fail here, not pass quietly.
CertificateIR scan_and_build(hhds::Graph& g) {
  const auto design = scan_design(g, {});
  return build_certificate(design, {});
}
}  // namespace

// The memory-port refusals, pinned to their whole text. Each case removes or
// re-drives one pin of build_mem's memory (write port 0, read port 1). The
// port blocks are checked in port order, so with two faults the first port's
// refusal is the one reported. A block that carries only a clock is a write
// port to pass.lean, not a gap (lg2lnast skips it), so it is refused as a
// write port without an address.
namespace {
std::string mem_refusal(MemFix& f) {
  try {
    scan_design(*f.g, {});
  } catch (const std::exception& e) {
    return e.what();
  }
  return "(accepted)";
}

void unpin(MemFix& f, const char* name, int port_idx) {
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name) + port_idx * stride).del_sink();
}

void repin(MemFix& f, const char* name, const hhds::Pin_class& drv) {
  auto sink = f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name));
  sink.del_sink();
  drv.connect_sink(sink);
}
}  // namespace

TEST(DesignScan, MemoryPortRefusalsKeepTheirText) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_port_refusals");
  int n = 0;
  auto fresh = [&] { return build_mem(lib, "port_refusal_" + std::to_string(n++), /*sync_read=*/false, /*fwd=*/0); };
  const auto head = [](const MemFix& f) { return "[ERROR] pass.lean: Memory node n_" + std::to_string(f.mem.get_debug_nid()); };
  const auto policy = [](const MemFix& f, std::string_view fwd, int undef) {
    return "[ERROR] pass.lean: memory node n_" + std::to_string(f.mem.get_debug_nid()) + " bits=8 size=4 addr_width=2 type=0 fwd="
           + std::string(fwd) + " undef=" + std::to_string(undef) + " posclk=1 wensize=1 rdports=1 wrports=1. ";
  };
  {
    auto f = fresh();
    unpin(f, "addr", 1);
    EXPECT_EQ(mem_refusal(f), head(f) + " read port missing addr.");
  }
  {
    auto f = fresh();
    unpin(f, "enable", 1);
    EXPECT_EQ(mem_refusal(f), head(f) + " read port missing enable.");
  }
  {
    auto f = fresh();
    unpin(f, "addr", 0);
    EXPECT_EQ(mem_refusal(f), head(f) + " write port missing addr.");
  }
  {
    auto f = fresh();
    unpin(f, "enable", 0);
    EXPECT_EQ(mem_refusal(f), head(f) + " write port missing enable.");
  }
  {
    auto f = fresh();
    unpin(f, "din", 0);
    EXPECT_EQ(mem_refusal(f), head(f) + " write port missing din.");
  }
  {
    auto f = fresh();
    unpin(f, "din", 0);
    unpin(f, "addr", 1);
    EXPECT_EQ(mem_refusal(f), head(f) + " write port missing din.") << "the first faulty port, in port order";
  }
  {
    auto f = fresh();
    const int stride = static_cast<int>(Ntype::Memory_port_stride);
    f.g->get_input_pin("clk").connect_sink(f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "clock_pin") + 2 * stride));
    EXPECT_EQ(mem_refusal(f), head(f) + " write port missing addr.") << "a clock-only block is a port to pass.lean";
  }
  {
    auto f = fresh();
    f.g->get_input_pin("we").connect_sink(f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "undef")));
    EXPECT_EQ(mem_refusal(f), policy(f, "none", 1) + "the `undef` matrix (ordering=\"none\") is not a constant.");
  }
  {
    auto f = fresh();
    livehd::graph_util::create_const(*f.g, *Dlop::from_pyrope("0ub?")).connect_sink(f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "undef")));
    EXPECT_EQ(mem_refusal(f), policy(f, "none", 1) + "the `undef` matrix has an unknown cell.");
  }
  {
    auto f = fresh();
    repin(f, "fwd", livehd::graph_util::create_const(*f.g, *Dlop::from_pyrope("0ub?")));
    EXPECT_EQ(mem_refusal(f), policy(f, "1", 0)
                                  + "the `fwd` read-during-write matrix is not a readable constant (non-constant driver, or an "
                                    "unknown cell), and this memory has both read and write ports, so the policy is observable. "
                                    "Refusing rather than assuming read-first.");
  }
}

// Port numbering on a memory whose ports interleave reads and writes around a
// gap (a port number nothing drives): read 0, gap, write 2, read 3. Reads and
// writes are numbered in port order, the gap is neither, read ordinal r's data
// comes out of driver pin `writes + r`, and `fwd` bit `r * writes + w` is row r,
// write w (graph/memory_ports.hpp, the convention lg2lnast and cgen read).
TEST(DesignScan, MemoryPortNumberingSkipsAGap) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_port_numbering");
  auto io = lib.create_io("port_numbering");
  int p = 0;
  for (const auto& [n, bits] : std::vector<std::pair<const char*, int>>{
           {"clk", 1},
           { "we", 1},
           { "wa", 2},
           {"ra0", 2},
           {"ra1", 2},
           {"din", 8}
  }) {
    io->add_input(n, p++);
    io->set_bits(n, bits);
    io->set_unsign(n, true);
  }
  for (const char* n : {"dout0", "dout1"}) {
    io->add_output(n, p++);
    io->set_bits(n, 8);
    io->set_unsign(n, true);
  }
  auto g = io->create_graph();
  auto mem = create_proven_memory(*g);
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  auto konst = [&](int64_t v) { return livehd::graph_util::create_const(*g, *Dlop::create_integer(v)); };
  auto pin = [&](const char* name, int idx, const hhds::Pin_class& drv) {
    drv.connect_sink(mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name) + idx * stride));
  };
  pin("bits", 0, konst(8));
  pin("size", 0, konst(4));
  pin("fwd", 0, konst(2));  // read ordinal 1 sees write ordinal 0's new data
  pin("wensize", 0, konst(1));
  pin("posclk", 0, konst(1));
  pin("type", 0, konst(0));
  for (const auto& [idx, ra] : std::vector<std::pair<int, const char*>>{
           {0, "ra0"},
           {3, "ra1"}
  }) {
    pin("addr", idx, g->get_input_pin(ra));
    pin("enable", idx, konst(1));
    pin("clock_pin", idx, g->get_input_pin("clk"));
    pin("rdport", idx, konst(1));
  }
  pin("addr", 2, g->get_input_pin("wa"));
  pin("din", 2, g->get_input_pin("din"));
  pin("enable", 2, g->get_input_pin("we"));
  pin("clock_pin", 2, g->get_input_pin("clk"));
  pin("rdport", 2, konst(0));
  for (int r = 0; r < 2; ++r) {
    auto dout = mem.create_driver_pin(1 + r);
    set_bits(dout, 8);
    livehd::graph_util::set_unsign(dout);
    dout.connect_sink(g->get_output_pin("dout" + std::to_string(r)));
  }

  DesignScan design;
  ASSERT_NO_THROW(design = scan_design(*g, {}));
  ASSERT_EQ(design.memories.size(), 1u);
  const auto& m = design.memories.begin()->second;
  EXPECT_EQ(m.read_ports, (std::vector<size_t>{0, 3}));
  EXPECT_EQ(m.write_ports, (std::vector<size_t>{2}));
  ASSERT_EQ(m.ports.size(), 4u);
  EXPECT_EQ(m.ports[0].driver_pid, 1u);
  EXPECT_EQ(m.ports[3].driver_pid, 2u);
  EXPECT_EQ(m.fwd_rows, (std::vector<std::vector<bool>>{{false}, {true}}));
  EXPECT_EQ(m.undef_rows, (std::vector<std::vector<bool>>{{false}, {false}}));
}

// A write ADDRESS fed from the read output is sampled at the edge: not a loop.
TEST(DesignScan, ClockedWriteAddressFeedbackIsNotACombinationalCycle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_waddr_fb");
  auto f = build_mem(lib, "waddr_fb", /*sync_read=*/false, /*fwd=*/0);
  feed_back(f, "addr", /*port_idx=*/0);
  EXPECT_NO_THROW(scan_and_build(*f.g)) << "a write port samples its address AT THE EDGE, so read -> write-address is feedback through the array";
}

// The read's OWN address fed from its own output closes with no edge between:
// a real zero-delay loop, and it must still be refused.
TEST(DesignScan, AsyncReadAddressFeedbackIsStillACycle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_raddr_fb");
  auto f = build_mem(lib, "raddr_fb", /*sync_read=*/false, /*fwd=*/0);
  feed_back(f, "addr", /*port_idx=*/1);
  EXPECT_THROW(scan_design(*f.g, {}), std::runtime_error) << "an ASYNC read output driving its own read address is a genuine combinational loop";
}

// A SYNCHRONOUS read is a register: its output cuts the dependency, so even a
// direct feedback to its own address is not combinational.
TEST(DesignScan, SyncReadOutputCutsTheDependency) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_sync_cut");
  auto f = build_mem(lib, "sync_cut", /*sync_read=*/true, /*fwd=*/0);
  feed_back(f, "addr", /*port_idx=*/1);
  EXPECT_NO_THROW(scan_and_build(*f.g)) << "a synchronous read output is state; it cannot be a combinational dependency";
}

// FORWARDING makes a write cone part of the read's VALUE -- `memory_lowering`
// chains the forwarded writes into the image before `MemRead`. So a read output
// reaching a forwarded write's ADDRESS really is a combinational loop, and the
// scan must keep seeing it. This is why the walk asks for `writes = true`;
// legalize's loop-check policy (`writes = false`) would hide it.
TEST(DesignScan, ForwardedWriteCycleStaysVisible) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_fwd_fb");
  auto f = build_mem(lib, "fwd_fb", /*sync_read=*/false, /*fwd=*/1);
  feed_back(f, "addr", /*port_idx=*/0);
  EXPECT_THROW(scan_design(*f.g, {}), std::runtime_error) << "with forwarding the write cone IS part of the read value, so this path closes combinationally";
}

// TWO read ports with independent addresses must still scan. The walk expands
// the UNION over every read port, so a second port is a second cone to cross,
// not a second chance to report a loop -- CORE-ET minion_dcache_top carries two
// 8-read-port memories, and over-reporting here would refuse the whole design.
TEST(DesignScan, TwoIndependentReadPortsAreNotACycle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_two_rd");
  auto f = build_mem(lib, "two_rd", /*sync_read=*/false, /*fwd=*/0, /*reads=*/2);
  feed_back(f, "addr", /*port_idx=*/0, /*from_read=*/1);
  EXPECT_NO_THROW(scan_and_build(*f.g)) << "two read ports whose addresses do not depend on each other are independent cones";
}

// MIXED read timing: the cell says 3 and the ports disagree.
//
// The scanner carries the timing PER PORT (`Memory_port_info::rd_sync`), but
// `memory_lowering` and the legacy emitter still branch on the cell-global
// `Memory_info::sync`, so one shape would be emitted for a memory that needs
// two. The refusal is the contract, and the diagnostic has to name WHICH ports
// split, because that is what sizes the per-port lowering work.
TEST(DesignScan, MixedReadTimingIsRefusedAndNamesTheSplit) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_mixed_rd");
  auto f = build_mem(lib, "mixed_rd", /*sync_read=*/false, /*fwd=*/0, /*reads=*/2);
  make_mixed_read(f, {Ntype::Memory_rdport_sync, Ntype::Memory_rdport_async});
  try {
    scan_design(*f.g, {});
    ADD_FAILURE() << "a memory whose read ports disagree on timing was accepted";
  } catch (const std::exception& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("Read ports disagree on timing"), std::string::npos) << what;
    EXPECT_NE(what.find("sync {1}"), std::string::npos) << what;
    EXPECT_NE(what.find("async {2}"), std::string::npos) << what;
  }
}

// The split is read from the PINS, not from the port order: swapping which read
// port is registered has to swap the two sets. A diagnostic built from the port
// index instead would print the same text either way and would be worthless as
// a sizing input.
TEST(DesignScan, MixedReadTimingSplitFollowsThePins) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_mixed_rd_swap");
  auto f = build_mem(lib, "mixed_rd_swap", /*sync_read=*/false, /*fwd=*/0, /*reads=*/2);
  make_mixed_read(f, {Ntype::Memory_rdport_async, Ntype::Memory_rdport_sync});
  try {
    scan_design(*f.g, {});
    ADD_FAILURE() << "a memory whose read ports disagree on timing was accepted";
  } catch (const std::exception& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("sync {2}"), std::string::npos) << what;
    EXPECT_NE(what.find("async {1}"), std::string::npos) << what;
  }
}

namespace {
// Replace one cell-global constant pin of an already built memory.
void repin_global(MemFix& f, const char* name, int64_t v) {
  auto sink = f.mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name));
  sink.del_sink();
  livehd::graph_util::create_const(*f.g, *Dlop::create_integer(v)).connect_sink(sink);
}
}  // namespace

// `posclk` = 2 (Memory_posclk_mixed): the ports commit on different edges. The
// domain code reads `posclk != 0` as rising, so before this refusal every
// falling-edge port was moved to the rising edge without a word (measured: a
// negedge write port fed by a posedge register stored the previous period's
// value, 6 of 8 periods wrong against Icarus). pass.single_edge skips such a
// memory, so the exporter is the last place to stop it.
TEST(DesignScan, MixedEdgeMemoryIsRefused) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_mixed_edge");
  auto f = build_mem(lib, "mixed_edge", /*sync_read=*/false, /*fwd=*/0);
  repin_global(f, "posclk", Ntype::Memory_posclk_mixed);
  expect_refusal(*f.g, "DIFFERENT clock edges");
}

// type = 2 is a COMBINATIONAL array: no state across cycles, and every read sees
// every write of the cycle. Exported as the persistent RAM with a per-port
// forwarding matrix, a second read port missed the cycle's write (measured on a
// two-read Pyrope `mut` array: 8 of 8 periods wrong, while `lhd sim` was right).
TEST(DesignScan, CombinationalArrayMemoryIsRefused) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_comb_array");
  auto f = build_mem(lib, "comb_array", /*sync_read=*/false, /*fwd=*/1, /*reads=*/2);
  repin_global(f, "type", Ntype::Memory_type_array);
  expect_refusal(*f.g, "COMBINATIONAL array");
}

// Rxor (`^a`) and Popcount have no certificate operator, so the scan alone
// refuses them; pass.lean first expands them with lower_counted_reductions_copy
// (the expansion pass.isabelle uses) into Get_mask bits joined by an Xor / Sum
// tree. The values are checked against Icarus by the Lean differential on
// inou/prp/tests/equiv/reduce_{xor,popcount}.prp.
TEST(DesignScan, CountedReductionsAreRefusedRawAndAcceptedLowered) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_reduce");
  auto io = lib.create_io("reduce");
  io->add_input("a", 1);
  io->set_bits("a", 8);
  io->set_unsign("a", true);
  io->add_output("x", 2);
  io->set_bits("x", 1);
  io->add_output("p", 3);
  io->set_bits("p", 4);
  auto g = io->create_graph();
  for (const auto& [op, out, bits] : {
           std::tuple{    Ntype_op::Rxor, "x", 1},
           std::tuple{Ntype_op::Popcount, "p", 4}
  }) {
    auto n = create_typed_node(*g, op);
    g->get_input_pin("a").connect_sink(n.create_sink_pin(Ntype::get_sink_pid(op, "a")));
    livehd::graph_util::create_const(*g, *Dlop::create_integer(8)).connect_sink(n.create_sink_pin(Ntype::get_sink_pid(op, "b")));
    auto d = n.create_driver_pin(0);
    set_bits(d, bits);
    livehd::graph_util::set_unsign(d);
    d.connect_sink(g->get_output_pin(out));
  }
  expect_refusal(*g, "unsupported certificate op(s): popcount");

  hhds::GraphLibrary scratch;
  const auto lowered = livehd::graph_util::lower_counted_reductions_copy(g, scratch);
  ASSERT_NE(lowered.get(), g.get()) << "a graph with reductions must be copied and expanded";
  DesignScan design;
  try {
    design = scan_design(*lowered, {});
  } catch (const std::exception& e) {
    FAIL() << "the expanded graph was refused: " << e.what();
  }
  std::map<ScanOp, int> ops;
  for (const auto& n : design.nodes) {
    ++ops[n.op];
  }
  EXPECT_GE(ops[ScanOp::GetMask], 8) << "one Get_mask per counted bit";
  EXPECT_GE(ops[ScanOp::Xor], 1) << "the parity tree";
  EXPECT_GE(ops[ScanOp::Sum], 1) << "the popcount tree";
}

// A SIGNED lane below the top of a Concat must contribute only its own bits.
// The certificate's SHL and Or read a narrower signed operand sign-extended to
// the result width, so `{hi, lo_signed, c}` with lo negative set every bit of
// `hi` (Pyrope equiv corpus: concat_tuple_lanes, zd = 504 for 472). The lowering
// now passes a signed lane through an UNSIGNED Or at its lane width first.
TEST(DesignScan, ConcatSignedMiddleLaneIsConfinedToItsWindow) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_concat_signed_mid");
  auto io = lib.create_io("concat_mid");
  io->add_input("hi", 1);
  io->set_bits("hi", 4);
  io->add_input("lo", 2);
  io->set_bits("lo", 3);
  io->add_input("c", 3);
  io->set_bits("c", 2);
  io->add_output("y", 1);
  io->set_bits("y", 9);
  auto g = io->create_graph();
  const auto hi = g->get_input_pin("hi");
  const auto lo = g->get_input_pin("lo");
  const auto c = g->get_input_pin("c");
  set_bits(hi, 4);
  livehd::graph_util::set_unsign(hi);
  set_bits(lo, 3);
  livehd::graph_util::set_sign(lo);
  set_bits(c, 2);
  livehd::graph_util::set_unsign(c);
  auto concat = create_typed_node(*g, Ntype_op::Concat);
  const auto width_pin
      = [&](int port, int value) { livehd::graph_util::create_const(*g, *Dlop::create_integer(value)).connect_sink(concat.create_sink_pin(port)); };
  hi.connect_sink(concat.create_sink_pin(0));  // MSB lane first
  width_pin(1, 4);
  lo.connect_sink(concat.create_sink_pin(2));
  width_pin(3, 3);
  c.connect_sink(concat.create_sink_pin(4));
  width_pin(5, 2);
  set_bits(concat.create_driver_pin(0), 9);
  concat.create_driver_pin(0).connect_sink(g->get_output_pin("y"));
  const auto design = scan_design(*g, {});
  const auto lo_it = std::find_if(design.inputs.begin(), design.inputs.end(), [](const Port& p) { return p.name == "lo"; });
  ASSERT_NE(lo_it, design.inputs.end());
  const auto lo_id = lo_it->id;
  bool confined = false;
  for (const auto& n : design.nodes) {
    if (n.op == ScanOp::Or && n.width == 3 && n.operands.size() == 1 && n.operands[0].driver.kind == PinKind::Input && n.operands[0].driver.id == lo_id) {
      confined = true;
    }
  }
  EXPECT_TRUE(confined) << "the signed 3-bit lane is not passed through an unsigned 3-bit Or before its shift";
}

// ONE WAY across two read ports is an ordinary DAG edge, not a cycle: read 0's
// data feeds read 1's address and nothing returns. Two reads of one array are
// two `MemRead` nodes over one image, and the certificate orders them like any
// other pair of nodes -- which it can only do because each read port is
// scheduled, and lowered, as its own unit.
TEST(DesignScan, OneWayCrossReadPortDependencyIsNotACycle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_cross_rd");
  auto f = build_mem(lib, "cross_rd", /*sync_read=*/false, /*fwd=*/0, /*reads=*/2);
  feed_back(f, "addr", /*port_idx=*/2, /*from_read=*/0);
  CertificateIR cert;
  ASSERT_NO_THROW(cert = scan_and_build(*f.g)) << "read 0 -> read 1's address has a valid order: read 0, the logic, then read 1";
  // Both reads are present, over ONE image: the array keeps a single state
  // identity however many ports read it.
  size_t reads = 0, images = 0;
  for (const auto& n : cert.nodes) {
    reads += n.op.kind == Operation::MemRead;
  }
  for (const auto& src : cert.sources) {
    images += src.kind == SourceKind::MemImage;
  }
  EXPECT_EQ(reads, 2u) << "each consumed read port must lower to its own MemRead";
  EXPECT_EQ(images, 1u) << "one memory, one image identity";
  EXPECT_EQ(cert.memories.size(), 1u);
}

// A RETURN dependency is a genuine loop and must still be refused: read 0's
// data feeds read 1's address AND read 1's data feeds read 0's address, with no
// edge anywhere between.
TEST(DesignScan, TwoWayCrossReadPortDependencyIsACycle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_cross_rd2");
  auto f = build_mem(lib, "cross_rd2", /*sync_read=*/false, /*fwd=*/0, /*reads=*/2);
  feed_back(f, "addr", /*port_idx=*/2, /*from_read=*/0);
  feed_back(f, "addr", /*port_idx=*/1, /*from_read=*/1);
  EXPECT_THROW(scan_design(*f.g, {}), std::runtime_error) << "read 0 -> read 1's address and read 1 -> read 0's address closes with no edge between";
}

// WHICH WRITE CONE a read depends on comes from that read's OWN row of the
// forwarding matrix, `fwd_rows[r][w]`, because that is what `lower_memory_read`
// chains into the image it reads. Here `fwd = 0b10` over one write port: read 1
// forwards write 0, read 0 does not.
//
// The shared `Memory_deps` helper cannot express this -- its `fwd_nonzero` is a
// whole-cell flag -- so asking it here would make BOTH of these a cycle and
// refuse a design that is perfectly ordinary.
TEST(DesignScan, ReadFirstPortSharingAnArrayWithAForwardingPortIsNotACycle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_row_readfirst");
  auto f = build_mem(lib, "row_readfirst", /*sync_read=*/false, /*fwd=*/0b10, /*reads=*/2);
  feed_back(f, "addr", /*port_idx=*/0, /*from_read=*/0);
  EXPECT_NO_THROW(scan_and_build(*f.g)) << "read 0's row does not forward write 0, so write 0's address is not part of read 0's value";
}

TEST(DesignScan, ForwardingPortReachingItsOwnForwardedWriteIsACycle) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_scan_mem_row_fwd");
  auto f = build_mem(lib, "row_fwd", /*sync_read=*/false, /*fwd=*/0b10, /*reads=*/2);
  feed_back(f, "addr", /*port_idx=*/0, /*from_read=*/1);
  EXPECT_THROW(scan_design(*f.g, {}), std::runtime_error) << "read 1's row DOES forward write 0, so write 0's address is part of read 1's value";
}

namespace {
// Two arrays in series: the second memory's write DATA is the first memory's
// read output. CORE-ET minion_dcache_top has exactly this pair (n_107860's
// dout drives n_107868's write din).
std::shared_ptr<hhds::Graph> build_chained_memories(hhds::GraphLibrary& lib, const std::string& mod, bool consumer_first) {
  auto io = lib.create_io(mod);
  int p = 0;
  for (const char* n : {"clk", "we"}) {
    io->add_input(n, p++);
    io->set_bits(n, 1);
    io->set_unsign(n, true);
  }
  for (const char* n : {"wa", "ra"}) {
    io->add_input(n, p++);
    io->set_bits(n, 2);
    io->set_unsign(n, true);
  }
  io->add_input("din", p++);
  io->set_bits("din", 8);
  io->set_unsign("din", true);
  io->add_output("dout", p++);
  io->set_bits("dout", 8);
  io->set_unsign("dout", true);

  auto gp = io->create_graph();
  auto* g = gp.get();
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  auto konst = [&](int64_t v) { return livehd::graph_util::create_const(*g, *Dlop::create_integer(v)); };
  auto build = [&](const hhds::Pin_class& wr_data, hhds::Node_class* out_mem) {
    auto mem = create_proven_memory(*g);
    if (out_mem != nullptr) {
      *out_mem = mem;
    }
    auto global = [&](const char* name, int64_t v) { konst(v).connect_sink(mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name))); };
    global("bits", 8);
    global("size", 4);
    global("fwd", 0);
    global("wensize", 1);
    global("posclk", 1);
    global("type", 0);
    auto port = [&](int idx, const char* name, const hhds::Pin_class& drv) {
      drv.connect_sink(mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name) + idx * stride));
    };
    port(0, "addr", g->get_input_pin("wa"));
    if (!wr_data.is_invalid()) {
      port(0, "din", wr_data);
    }
    port(0, "enable", g->get_input_pin("we"));
    port(0, "clock_pin", g->get_input_pin("clk"));
    port(0, "rdport", konst(0));
    port(1, "addr", g->get_input_pin("ra"));
    port(1, "enable", konst(1));
    port(1, "clock_pin", g->get_input_pin("clk"));
    port(1, "rdport", konst(1));
    auto dout = mem.create_driver_pin(1);
    set_bits(dout, 8);
    livehd::graph_util::set_unsign(dout);
    return dout;
  };
  if (consumer_first) {
    // The CONSUMER memory exists before the producer it will read: its write
    // `din` sink is connected only once the producer has been built.
    hhds::Node_class consumer;
    const auto consumer_dout = build(hhds::Pin_class(), &consumer);
    const auto producer_dout = build(g->get_input_pin("din"), nullptr);
    producer_dout.connect_sink(consumer.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, "din")));
    consumer_dout.connect_sink(g->get_output_pin("dout"));
    return gp;
  }
  const auto first = build(g->get_input_pin("din"), nullptr);
  const auto second = build(first, nullptr);
  second.connect_sink(g->get_output_pin("dout"));
  return gp;
}
}  // namespace

// A memory's WRITE side is a next-state function and may read anything in the
// design, including another memory. Lowering both sides at the Memory node's
// own place in the topological order makes this pair unschedulable: the second
// memory would have to be lowered both before its own read consumers and after
// the first memory's. The write side is therefore emitted after every node,
// exactly like a flop's `din`.
//
// BOTH CREATION ORDERS. The graph's node order is not the certificate's, but it
// is what the scan walks from, so a scheduler that happened to work only when
// the producing memory was built first would pass a one-sided test.
TEST(CertificateIr, MemoryWriteDataFromAnotherMemorysRead) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cert_mem_chain");
  auto g = build_chained_memories(lib, "mem_chain", /*consumer_first=*/false);
  EXPECT_NO_THROW(scan_and_build(*g)) << "a memory's next-state cone may name another memory's read output";
}

TEST(CertificateIr, MemoryWriteDataFromAnotherMemorysReadConsumerBuiltFirst) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_cert_mem_chain_rev");
  auto g = build_chained_memories(lib, "mem_chain_rev", /*consumer_first=*/true);
  EXPECT_NO_THROW(scan_and_build(*g)) << "the schedule must not depend on which memory node was created first";
}

// ── rolled loops ────────────────────────────────────────────────────────────
//
// A loop with a run-time `break` stays ROLLED even under compile.unroll: one
// compact loop Sub stands for every iteration, and its carry feeds itself.
// Hand-built here in the shape the front end gives
//   for i in 0..<count { if stop#[i] != 0 { break }  acc = acc + 1 }
// The body takes the index `i`, the activation `__valid`, the invariant `stop`
// and the carry `acc_in`; it returns `__next_active` (no break in this
// iteration) and the next carry.
constexpr hhds::Port_id kLoopI = 1;
constexpr hhds::Port_id kLoopValid = 2;
constexpr hhds::Port_id kLoopStop = 3;
constexpr hhds::Port_id kLoopAccIn = 4;
constexpr hhds::Port_id kLoopNext = 5;
constexpr hhds::Port_id kLoopAccOut = 6;

std::shared_ptr<hhds::GraphIO> build_break_body(hhds::GraphLibrary& lib, const std::string& name) {
  using namespace livehd::graph_util;
  auto io = lib.create_io(name);
  io->add_input("i", kLoopI);
  io->add_input("__valid", kLoopValid);
  io->add_input("stop", kLoopStop);
  io->add_input("acc_in", kLoopAccIn);
  io->add_output("__next_active", kLoopNext);
  io->add_output("acc_out", kLoopAccOut);
  for (const auto& [port, bits] : std::vector<std::pair<std::string, uint32_t>>{
           {            "i",  4},
           {      "__valid",  1},
           {         "stop",  8},
           {       "acc_in", 12},
           {"__next_active",  1},
           {      "acc_out", 12}
  }) {
    io->set_bits(port, bits);
    io->set_unsign(port, true);
  }
  auto body = io->create_graph();
  auto stop = body->get_input_pin("stop");
  auto i = body->get_input_pin("i");
  auto acc_in = body->get_input_pin("acc_in");
  set_ubits(stop, 8);
  set_ubits(i, 4);
  set_ubits(acc_in, 12);
  // bit = (stop >> i) & 1
  auto sra = create_typed_node(*body, Ntype_op::SRA);
  stop.connect_sink(sra.create_sink_pin(0));
  i.connect_sink(sra.create_sink_pin(1));
  auto shifted = sra.create_driver_pin(0);
  set_ubits(shifted, 8);
  auto bit = create_typed_node(*body, Ntype_op::And);
  shifted.connect_sink(setup_sink_pid(bit, 0));
  create_const(*body, *Dlop::create_integer(1)).connect_sink(setup_sink_pid(bit, 0));
  auto brk = bit.create_driver_pin(0);
  set_ubits(brk, 1);
  // __next_active = !bit
  auto keep_going = create_typed_node(*body, Ntype_op::Not);
  brk.connect_sink(keep_going.create_sink_pin(0));
  set_ubits(keep_going.create_driver_pin(0), 1);
  keep_going.create_driver_pin(0).connect_sink(body->get_output_pin("__next_active"));
  // acc_out = bit ? acc_in : acc_in + 1
  auto inc = create_typed_node(*body, Ntype_op::Sum);
  acc_in.connect_sink(inc.create_sink_pin(0));
  create_const(*body, *Dlop::create_integer(1)).connect_sink(inc.create_sink_pin(2));
  set_ubits(inc.create_driver_pin(0), 12);
  auto pick = create_typed_node(*body, Ntype_op::Mux);
  brk.connect_sink(pick.create_sink_pin(0));
  inc.create_driver_pin(0).connect_sink(pick.create_sink_pin(1));
  acc_in.connect_sink(pick.create_sink_pin(2));
  set_ubits(pick.create_driver_pin(0), 12);
  pick.create_driver_pin(0).connect_sink(body->get_output_pin("acc_out"));
  return io;
}

// One compact loop Sub of `body` in `parent`: `stop` and the carry seed come
// from `stop` / `seed`, the carried result goes to `result`. The activation of
// the first iteration is the constant 1 (the loop is always entered); HHDS
// wants exactly one external driver on it.
hhds::Node_class add_break_loop(hhds::Graph& parent, const std::shared_ptr<hhds::GraphIO>& body, uint64_t count, const hhds::Pin_class& stop,
                                const hhds::Pin_class& seed, const hhds::Pin_class& result) {
  auto loop = create_typed_node(parent, Ntype_op::Sub);
  loop.set_subnode(body);
  loop.set_name("u_loop_0");
  stop.connect_sink(loop.create_sink_pin(kLoopStop));
  seed.connect_sink(loop.create_sink_pin(kLoopAccIn));
  livehd::graph_util::create_const(parent, *Dlop::create_integer(1)).connect_sink(loop.create_sink_pin(kLoopValid));
  loop.create_driver_pin(kLoopAccOut).connect_sink(result);
  hhds::Subnode_loop d;
  d.first = 0;
  d.step = 1;
  d.count = count;
  d.index_input = kLoopI;
  d.activation_input = kLoopValid;
  d.next_active_output = kLoopNext;
  loop.set_subnode(body, d);
  loop.create_driver_pin(kLoopAccOut).connect_sink(loop.create_sink_pin(kLoopAccIn));  // the carry
  return loop;
}

std::shared_ptr<hhds::Graph> make_loop_parent(hhds::GraphLibrary& lib, const std::string& name) {
  auto io = lib.create_io(name);
  io->add_input("stop", 1);
  io->add_output("total", 2);
  io->set_bits("stop", 8);
  io->set_unsign("stop", true);
  io->set_bits("total", 12);
  io->set_unsign("total", true);
  auto g = io->create_graph();
  livehd::graph_util::set_ubits(g->get_input_pin("stop"), 8);
  return g;
}

size_t count_nodes(const hhds::Graph& g, const std::function<bool(const hhds::Node_class&)>& pred) {
  size_t n = 0;
  for (auto node : g.body().nodes()) {
    n += pred(node) ? 1 : 0;
  }
  return n;
}

size_t count_ops(const DesignScan& design, ScanOp op) {
  return static_cast<size_t>(std::ranges::count_if(design.nodes, [op](const auto& n) { return n.op == op; }));
}

const auto is_sub = [](const hhds::Node_class& n) { return livehd::graph_util::type_op_of(n) == Ntype_op::Sub; };
const auto is_loop_sub = [](const hhds::Node_class& n) { return n.is_loop_subnode(); };

// The negative control and the fix, on one graph. Unrealized, the scan refuses
// the loop by name (this is what keeps a skipped realization from passing);
// realized, every iteration is its own logic in a private copy, the copy
// exports, and the source graph still holds its one compact loop.
TEST(LoopRealize, RolledLoopWithRuntimeBreakExportsOnlyAfterRealization) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_loop_realize_break");
  auto body = build_break_body(lib, "lrb.__loop0");
  auto parent = make_loop_parent(lib, "lrb");
  (void)add_break_loop(*parent, body, 4, parent->get_input_pin("stop"), livehd::graph_util::create_const(*parent, *Dlop::create_integer(0)),
                       parent->get_output_pin("total"));
  const auto body_nodes = count_nodes(*body->get_graph(), [](const auto&) { return true; });

  try {
    (void)scan_design(*parent, {});
    ADD_FAILURE() << "a rolled loop must be refused when it is not realized first";
  } catch (const std::runtime_error& e) {
    EXPECT_NE(std::string(e.what()).find("ROLLED loop"), std::string::npos) << e.what();
  }

  hhds::GraphLibrary scratch;
  const auto flat = realize_rolled_loops_copy(parent, scratch);
  ASSERT_TRUE(flat);
  ASSERT_NE(flat.get(), parent.get()) << "the loop is realized in a private copy";
  EXPECT_EQ(count_nodes(*flat, is_sub), 0u) << "every iteration is spliced into the top";

  // The source graphs are untouched.
  EXPECT_EQ(count_nodes(*parent, is_loop_sub), 1u);
  EXPECT_EQ(count_nodes(*parent, is_sub), 1u);
  EXPECT_EQ(count_nodes(*body->get_graph(), [](const auto&) { return true; }), body_nodes);

  DesignScan design;
  ASSERT_NO_THROW(design = scan_design(*flat, {}));
  ASSERT_EQ(design.inputs.size(), 1u);
  ASSERT_EQ(design.outputs.size(), 1u);
  // One body per iteration: four shifts, four increments, four carry selects
  // of the body plus the three activation bypasses between iterations.
  EXPECT_EQ(count_ops(design, ScanOp::SRA), 4u);
  EXPECT_EQ(count_ops(design, ScanOp::Sum), 4u);
  EXPECT_EQ(count_ops(design, ScanOp::Mux), 4u + 3u);
  const auto cert = build_certificate(design, {});
  EXPECT_FALSE(render_dcert(cert).empty());

  // A graph with no rolled loop is returned as is: no copy.
  hhds::GraphLibrary again;
  EXPECT_EQ(realize_rolled_loops_copy(flat, again).get(), flat.get());
}

// A rolled loop inside a rolled loop's body: splicing an outer iteration brings
// the inner loop into the top, and the next round realizes it.
TEST(LoopRealize, NestedRolledLoopsAreRealizedLevelByLevel) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_loop_realize_nested");
  auto inner = build_break_body(lib, "nest.__loop0.__loop0");

  // The outer body: index `o` (unused), invariant `stop`, carry `acc_in` ->
  // `acc_out` through the inner loop.
  auto oio = lib.create_io("nest.__loop0");
  oio->add_input("o", 1);
  oio->add_input("stop", 2);
  oio->add_input("acc_in", 3);
  oio->add_output("acc_out", 4);
  for (const auto& [port, bits] : std::vector<std::pair<std::string, uint32_t>>{
           {      "o",  2},
           {   "stop",  8},
           { "acc_in", 12},
           {"acc_out", 12}
  }) {
    oio->set_bits(port, bits);
    oio->set_unsign(port, true);
  }
  auto outer_body = oio->create_graph();
  livehd::graph_util::set_ubits(outer_body->get_input_pin("stop"), 8);
  livehd::graph_util::set_ubits(outer_body->get_input_pin("acc_in"), 12);
  (void)add_break_loop(*outer_body, inner, 4, outer_body->get_input_pin("stop"), outer_body->get_input_pin("acc_in"), outer_body->get_output_pin("acc_out"));

  auto parent = make_loop_parent(lib, "nest");
  auto outer = create_typed_node(*parent, Ntype_op::Sub);
  outer.set_subnode(oio);
  outer.set_name("u_loop_0");
  parent->get_input_pin("stop").connect_sink(outer.create_sink_pin(2));
  livehd::graph_util::create_const(*parent, *Dlop::create_integer(0)).connect_sink(outer.create_sink_pin(3));
  outer.create_driver_pin(4).connect_sink(parent->get_output_pin("total"));
  hhds::Subnode_loop d;
  d.count = 2;
  d.index_input = static_cast<hhds::Port_id>(1);
  outer.set_subnode(oio, d);
  outer.create_driver_pin(4).connect_sink(outer.create_sink_pin(3));

  EXPECT_THROW((void)scan_design(*parent, {}), std::runtime_error);

  hhds::GraphLibrary scratch;
  const auto flat = realize_rolled_loops_copy(parent, scratch);
  ASSERT_TRUE(flat);
  EXPECT_EQ(count_nodes(*flat, is_sub), 0u) << "both levels are spliced into the top";
  EXPECT_EQ(count_nodes(*parent, is_loop_sub), 1u);
  EXPECT_EQ(count_nodes(*outer_body, is_loop_sub), 1u);

  DesignScan design;
  ASSERT_NO_THROW(design = scan_design(*flat, {}));
  EXPECT_EQ(count_ops(design, ScanOp::SRA), 2u * 4u) << "one inner body per (outer, inner) iteration";

  // Both bodies get no certificate of their own; the top does.
  EXPECT_EQ(loop_body_only({parent, outer_body, inner->get_graph()}), (std::vector<bool>{false, true, true}));
  // A body whose parent is not in the set is a design in its own right.
  EXPECT_EQ(loop_body_only({inner->get_graph()}), (std::vector<bool>{false}));
}

struct ArrFix {
  std::shared_ptr<hhds::Graph> g;
  hhds::Node_class mem;
  hhds::Pin_class sink(const char* name, int block) const {
    return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, name) + block * Ntype::Memory_port_stride);
  }
  void redrive(const char* name, int block, const hhds::Pin_class& driver) const {
    auto s = sink(name, block);
    s.del_sink();
    driver.connect_sink(s);
  }
  hhds::Pin_class konst(int64_t v) const { return livehd::graph_util::create_const(*g, *Dlop::create_integer(v)); }
};

ArrFix build_array(hhds::GraphLibrary& lib, const std::string& mod, int64_t fwd = 15, bool with_update = true, int entry_bits = 8) {
  auto io = lib.create_io(mod);
  int p = 0;
  const auto in = [&](const std::string& n, int bits) {
    io->add_input(n, p++);
    io->set_bits(n, bits);
    io->set_unsign(n, true);
  };
  const auto out = [&](const std::string& n, int bits) {
    io->add_output(n, p++);
    io->set_bits(n, bits);
    io->set_unsign(n, true);
  };
  for (int k = 0; k < 2; ++k) {
    const auto s = std::to_string(k);
    in("we" + s, 1);
    in("wa" + s, 2);
    in("d" + s, entry_bits);
    in("ra" + s, 2);
  }
  in("upd", 4 * entry_bits);
  in("wide", 4);
  in("upd40", 40);
  out("dout0", entry_bits);
  out("dout1", entry_bits);
  out("all", 4 * entry_bits);

  ArrFix f;
  f.g = io->create_graph();
  auto* g = f.g.get();
  f.mem = create_proven_memory(*g);
  f.konst(entry_bits).connect_sink(f.sink("bits", 0));
  f.konst(4).connect_sink(f.sink("size", 0));
  f.konst(Ntype::Memory_type_array).connect_sink(f.sink("type", 0));
  if (fwd >= 0) {
    f.konst(fwd).connect_sink(f.sink("fwd", 0));
  }
  if (with_update) {
    g->get_input_pin("upd").connect_sink(f.sink("update", 0));
  }
  for (int k = 0; k < 2; ++k) {
    const auto s = std::to_string(k);
    g->get_input_pin("wa" + s).connect_sink(f.sink("addr", k));
    g->get_input_pin("d" + s).connect_sink(f.sink("din", k));
    g->get_input_pin("we" + s).connect_sink(f.sink("enable", k));
    f.konst(Ntype::Memory_rdport_write).connect_sink(f.sink("rdport", k));
    g->get_input_pin("ra" + s).connect_sink(f.sink("addr", 2 + k));
    f.konst(1).connect_sink(f.sink("enable", 2 + k));
    f.konst(Ntype::Memory_rdport_async).connect_sink(f.sink("rdport", 2 + k));
    auto dout = f.mem.create_driver_pin(livehd::graph_util::memory_read_output(2, k));
    set_bits(dout, entry_bits);
    livehd::graph_util::set_unsign(dout);
    dout.connect_sink(g->get_output_pin("dout" + s));
  }
  auto all = f.mem.create_driver_pin(Ntype::Memory_readall_pid);
  set_bits(all, 4 * entry_bits);
  livehd::graph_util::set_unsign(all);
  all.connect_sink(g->get_output_pin("all"));
  return f;
}

std::map<Ntype_op, int> graph_ops(const hhds::Graph& g) {
  std::map<Ntype_op, int> ops;
  for (auto node : const_cast<hhds::Graph&>(g).body().nodes()) {
    ++ops[livehd::graph_util::type_op_of(node)];
  }
  return ops;
}

void expect_array_refusal(const std::shared_ptr<hhds::Graph>& g, std::string_view needle) {
  hhds::GraphLibrary scratch;
  try {
    (void)lower_comb_arrays_copy(g, scratch);
    ADD_FAILURE() << "expected the lowering to refuse, mentioning: " << needle;
  } catch (const std::exception& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find(std::string(needle)), std::string::npos) << "refused, but not for the expected reason: " << what;
    EXPECT_NE(what.find("combinational array (type=2)"), std::string::npos) << what;
  }
}

hhds::Pin_class signed_copy(ArrFix& f, const hhds::Pin_class& src, int bits) {
  auto n = create_typed_node(*f.g, Ntype_op::Or);
  src.connect_sink(livehd::graph_util::setup_sink_by_name(n, "as"));
  auto o = n.create_driver_pin(0);
  livehd::graph_util::set_sbits(o, bits);
  return o;
}

TEST(CombArrayLower, LowersEveryAccessIntoCertificateOps) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_comb_array_lower");
  auto f = build_array(lib, "comb_array_lower");
  expect_refusal(*f.g, "COMBINATIONAL array");
  hhds::GraphLibrary scratch;
  size_t lowered = 0;
  const auto low = lower_comb_arrays_copy(f.g, scratch, &lowered);
  EXPECT_EQ(lowered, 1u);
  ASSERT_NE(low.get(), f.g.get()) << "a graph with a combinational array must be copied";
  EXPECT_EQ(graph_ops(*f.g)[Ntype_op::Memory], 1) << "the caller's graph is untouched";
  auto ops = graph_ops(*low);
  EXPECT_EQ(ops[Ntype_op::Memory], 0) << "no Memory cell is left";
  EXPECT_EQ(ops[Ntype_op::EQ], 2 * (1 + 4) + 2 * 4);
  EXPECT_EQ(ops[Ntype_op::Mux], 2 * 4 * 2 + 2 * 4);
  EXPECT_EQ(ops[Ntype_op::Get_mask], 4 + 2);
  EXPECT_EQ(ops[Ntype_op::SHL], 3);
  EXPECT_EQ(ops[Ntype_op::Or], 1);
  EXPECT_EQ(ops[Ntype_op::Sext], 0);
  DesignScan design;
  try {
    design = scan_design(*low, {});
  } catch (const std::exception& e) {
    FAIL() << "the lowered graph was refused: " << e.what();
  }
  EXPECT_TRUE(design.memories.empty());
  EXPECT_EQ(design.outputs.size(), 3u);
}

TEST(CombArrayLower, ZeroBaseAndNoMatrix) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_comb_array_zero_base");
  auto f = build_array(lib, "comb_array_zero_base", -1, false);
  hhds::GraphLibrary scratch;
  const auto low = lower_comb_arrays_copy(f.g, scratch);
  auto ops = graph_ops(*low);
  EXPECT_EQ(ops[Ntype_op::Memory], 0);
  EXPECT_EQ(ops[Ntype_op::Get_mask], 2) << "only each write's data";
  EXPECT_NO_THROW((void)scan_design(*low, {}));
}

TEST(CombArrayLower, SignedReadsAreSignExtended) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_comb_array_signed_read");
  auto f = build_array(lib, "comb_array_signed_read");
  for (int k = 0; k < 2; ++k) {
    livehd::graph_util::set_sbits(f.mem.create_driver_pin(livehd::graph_util::memory_read_output(2, k)), 8);
  }
  hhds::GraphLibrary scratch;
  const auto low = lower_comb_arrays_copy(f.g, scratch);
  EXPECT_EQ(graph_ops(*low)[Ntype_op::Sext], 2);
  int seen = 0;
  for (auto node : low->body().nodes()) {
    if (livehd::graph_util::type_op_of(node) != Ntype_op::Sext) {
      continue;
    }
    const auto b = livehd::graph_util::get_driver_of_sink_name(node, "b");
    ASSERT_FALSE(b.is_invalid());
    const Dlop* v = b.const_value();
    ASSERT_NE(v, nullptr);
    ASSERT_TRUE(v->is_just_i64());
    EXPECT_EQ(v->to_just_i64(), 8);
    ++seen;
  }
  EXPECT_EQ(seen, 2);
  EXPECT_NO_THROW((void)scan_design(*low, {}));
}

int mux_hops_to_base(hhds::Graph& g, const char* out) {
  auto drivers = g.get_output_pin(out).get_driver_pins();
  int hops = 0;
  while (drivers.size() == 1 && livehd::graph_util::type_op_of(drivers.front().get_master_node()) == Ntype_op::Mux) {
    ++hops;
    hhds::Pin_class next;
    for (auto sink : drivers.front().get_master_node().inp_sorted_pins()) {
      if (sink.get_port_id() == 2) {
        next = sink;
      }
    }
    if (next.is_invalid()) {
      return -1;
    }
    drivers = next.get_driver_pins();
  }
  return drivers.size() == 1 && livehd::graph_util::type_op_of(drivers.front().get_master_node()) == Ntype_op::Get_mask ? hops : -1;
}

TEST(CombArrayLower, ReadsSeeTheirPrefixOfWrites) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_comb_array_prefix");
  auto f = build_array(lib, "comb_array_prefix", 0b1101);
  hhds::GraphLibrary scratch;
  const auto low = lower_comb_arrays_copy(f.g, scratch);
  auto ops = graph_ops(*low);
  EXPECT_EQ(ops[Ntype_op::Memory], 0);
  EXPECT_EQ(ops[Ntype_op::Mux], 2 * 4 * 2 + 2 * 4);
  EXPECT_EQ(mux_hops_to_base(*low, "dout0"), 1 + 1) << "read 0: its chain, then write 0's Mux";
  EXPECT_EQ(mux_hops_to_base(*low, "dout1"), 1 + 2) << "read 1: its chain, then both writes' Muxes";
  EXPECT_NO_THROW((void)scan_design(*low, {}));

  auto& lib2 = livehd::Hhds_graph_library::instance("lgdb_comb_array_prefix_all");
  auto all = build_array(lib2, "comb_array_prefix_all");
  hhds::GraphLibrary scratch2;
  const auto low2 = lower_comb_arrays_copy(all.g, scratch2);
  EXPECT_EQ(mux_hops_to_base(*low2, "dout0"), 1 + 2);
  EXPECT_EQ(mux_hops_to_base(*low2, "dout1"), 1 + 2);
}

uint64_t value_of(const hhds::Pin_class& pin, const std::map<std::string, uint64_t>& in) {
  if (pin.is_invalid()) {
    ADD_FAILURE() << "an input has no driver";
    return 0;
  }
  if (const Dlop* v = pin.const_value(); v != nullptr) {
    return static_cast<uint64_t>(v->to_just_i64());
  }
  if (livehd::graph_util::is_graph_input_pin(pin)) {
    return in.at(std::string(livehd::graph_util::pin_name_of(pin)));
  }
  const auto node = pin.get_master_node();
  const auto op = livehd::graph_util::type_op_of(node);
  std::vector<uint64_t> v;
  for (auto sink : node.inp_sorted_pins()) {
    for (const auto& d : sink.get_driver_pins()) {
      v.push_back(value_of(d, in));
    }
  }
  const auto named = [&](std::string_view name) { return value_of(livehd::graph_util::get_driver_of_sink_name(node, name), in); };
  if ((op == Ntype_op::Mux && v.size() != 3) || (op == Ntype_op::EQ && v.size() != 2)) {
    ADD_FAILURE() << Ntype::get_name(op) << " is left with " << v.size() << " input(s)";
    return 0;
  }
  switch (op) {
    case Ntype_op::Mux     : return v[0] != 0 ? v[2] : v[1];
    case Ntype_op::EQ      : return v[0] == v[1] ? 1 : 0;
    case Ntype_op::Or      : return std::accumulate(v.begin(), v.end(), uint64_t{0}, std::bit_or<>());
    case Ntype_op::SHL     : return named("a") << named("b");
    case Ntype_op::Get_mask: {
      const auto lo = named("lo");
      return (named("a") >> lo) & ((uint64_t{1} << (named("hi") - lo)) - 1);
    }
    default: ADD_FAILURE() << "no value for " << Ntype::get_name(op); return 0;
  }
}

// Lowers a four-entry array and compares it with a plain one, in the order write 0, read 0, write 1, read 1. When `own` names a pin ("addr", "din"
// or "enable") and a port, read 0 drives that pin.
void expect_array_values(const std::string& mod, int entry_bits, const char* own = nullptr, int own_port = 0) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + mod);
  auto f = build_array(lib, mod, 0b1101, true, entry_bits);
  if (own != nullptr) {
    f.redrive(own, own_port, f.mem.create_driver_pin(livehd::graph_util::memory_read_output(2, 0)));
  }
  hhds::GraphLibrary scratch;
  const auto low = lower_comb_arrays_copy(f.g, scratch);
  EXPECT_NO_THROW((void)scan_design(*low, {}));
  const auto out = [&](const char* name, const std::map<std::string, uint64_t>& in) {
    const auto drivers = low->get_output_pin(name).get_driver_pins();
    return drivers.size() == 1 ? value_of(drivers.front(), in) : ~uint64_t{0};
  };
  const uint64_t mask = (uint64_t{1} << entry_bits) - 1;
  std::mt19937 rng(7);
  for (int n = 0; n < 200; ++n) {
    std::map<std::string, uint64_t> in{
        {"upd", rng() & ((uint64_t{1} << (4 * entry_bits)) - 1)}
    };
    std::vector<uint64_t> entry(4);
    for (int i = 0; i < 4; ++i) {
      entry[i] = (in["upd"] >> (entry_bits * i)) & mask;
    }
    for (const auto* k : {"0", "1"}) {
      const auto s = std::string(k);
      in["we" + s] = rng() % 2;
      in["wa" + s] = rng() % 4;
      in["d" + s] = rng() & mask;
      in["ra" + s] = rng() % 4;
    }
    uint64_t read0 = 0;
    const auto operand = [&](const char* name, int port, const char* input) {
      return own != nullptr && port == own_port && std::string_view(own) == name ? read0 : in[input];
    };
    if (in["we0"] != 0) {
      entry[in["wa0"]] = in["d0"];
    }
    read0 = entry[in["ra0"]];
    if (operand("enable", 1, "we1") != 0) {
      entry[operand("addr", 1, "wa1")] = operand("din", 1, "d1");
    }
    ASSERT_EQ(out("dout0", in), read0) << "vector " << n;
    ASSERT_EQ(out("dout1", in), entry[operand("addr", 3, "ra1")]) << "vector " << n;
    ASSERT_EQ(out("all", in), entry[0] | entry[1] << entry_bits | entry[2] << (2 * entry_bits) | entry[3] << (3 * entry_bits)) << "vector " << n;
  }
}

TEST(CombArrayLower, ReadsReturnWhatAPlainArrayHolds) { expect_array_values("comb_array_values", 8); }

TEST(CombArrayLower, AnOwnReadCanDriveAReadAddress) { expect_array_values("comb_array_own_raddr", 2, "addr", 3); }

TEST(CombArrayLower, AnOwnReadCanDriveAWriteAddress) { expect_array_values("comb_array_own_waddr", 2, "addr", 1); }

TEST(CombArrayLower, AnOwnReadCanDriveWriteData) { expect_array_values("comb_array_own_din", 2, "din", 1); }

TEST(CombArrayLower, AnOwnReadCanDriveAWriteEnable) { expect_array_values("comb_array_own_enable", 2, "enable", 1); }

TEST(CombArrayLower, AReadThatNeedsItselfIsALoop) {
  const auto looped = [](const std::string& mod, const char* name, int port) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + mod);
    auto f = build_array(lib, mod, 15, true, 2);
    f.redrive(name, port, f.mem.create_driver_pin(livehd::graph_util::memory_read_output(2, 0)));
    hhds::GraphLibrary scratch;
    const auto low = lower_comb_arrays_copy(f.g, scratch);
    expect_refusal(*low, "combinational cycle");
  };
  looped("comb_array_loop_raddr", "addr", 2);
  looped("comb_array_loop_waddr", "addr", 1);
  looped("comb_array_loop_din", "din", 1);
  looped("comb_array_loop_enable", "enable", 1);
}

TEST(CombArrayLower, RefusesAReadThatCanBeOff) {
  const auto with = [](const std::string& mod, const std::function<void(ArrFix&)>& edit) {
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + mod);
    auto f = build_array(lib, mod);
    edit(f);
    return f.g;
  };
  const auto refused = [&](const std::string& mod, const std::function<void(ArrFix&)>& edit) {
    expect_array_refusal(with(mod, edit), "read port 3's `enable` is not tied on");
  };
  refused("comb_array_read_en_signal", [](ArrFix& f) { f.redrive("enable", 3, f.g->get_input_pin("we0")); });
  refused("comb_array_read_en_own", [](ArrFix& f) { f.redrive("enable", 3, f.mem.create_driver_pin(livehd::graph_util::memory_read_output(2, 0))); });
  refused("comb_array_read_en_zero", [](ArrFix& f) { f.redrive("enable", 3, f.konst(0)); });
  refused("comb_array_read_en_unknown", [](ArrFix& f) { f.redrive("enable", 3, livehd::graph_util::create_const(*f.g, *Dlop::from_pyrope("0ub?"))); });
  refused("comb_array_read_en_missing", [](ArrFix& f) { f.sink("enable", 3).del_sink(); });

  hhds::GraphLibrary scratch;
  EXPECT_NO_THROW((void)lower_comb_arrays_copy(with("comb_array_read_en_ones", [](ArrFix& f) { f.redrive("enable", 3, f.konst(-1)); }), scratch));
}

TEST(CombArrayLower, GraphWithoutArrayIsNotCopied) {
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_comb_array_none");
  auto f = build_mem(lib, "no_comb_array", false, 0);
  hhds::GraphLibrary scratch;
  size_t lowered = 7;
  const auto same = lower_comb_arrays_copy(f.g, scratch, &lowered);
  EXPECT_EQ(same.get(), f.g.get());
  EXPECT_EQ(lowered, 0u);
}

TEST(CombArrayLower, RefusesWhatItDoesNotCover) {
  int n = 0;
  const auto fresh = [&](int64_t fwd = 15, bool with_update = true) {
    const auto mod = "comb_array_refuse_" + std::to_string(n++);
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + mod);
    return build_array(lib, mod, fwd, with_update);
  };
  {
    auto f = fresh();
    f.konst(1).connect_sink(f.sink("reset", 0));
    expect_array_refusal(f.g, "has a `reset`");
  }
  {
    auto f = fresh();
    f.konst(1).connect_sink(f.sink("update_enable", 0));
    expect_array_refusal(f.g, "`update_enable`");
  }
  {
    auto f = fresh();
    f.konst(2).connect_sink(f.sink("wensize", 0));
    expect_array_refusal(f.g, "byte-enable lanes");
  }
  {
    auto f = fresh();
    f.konst(1).connect_sink(f.sink("undef", 0));
    expect_array_refusal(f.g, "`undef` matrix");
  }
  {
    auto f = fresh();
    f.redrive("rdport", 2, f.konst(Ntype::Memory_rdport_sync));
    expect_array_refusal(f.g, "synchronous read");
  }
  {
    auto f = fresh();
    f.redrive("rdport", 2, f.g->get_input_pin("we0"));
    expect_array_refusal(f.g, "`rdport` is not a known constant");
  }
  {
    auto f = fresh();
    f.redrive("rdport", 2, f.konst(3));
    expect_array_refusal(f.g, "unknown `rdport` kind");
  }
  {
    auto f = fresh(0b1110);
    expect_array_refusal(f.g, "not a prefix of the writes");
  }
  {
    auto f = fresh();
    f.redrive("fwd", 0, f.g->get_input_pin("we0"));
    expect_array_refusal(f.g, "forwarding matrix is not a known constant");
  }
  {
    auto f = fresh();
    f.redrive("addr", 0, signed_copy(f, f.g->get_input_pin("wa0"), 2));
    expect_array_refusal(f.g, "address is signed");
  }
  {
    auto f = fresh();
    f.redrive("addr", 1, f.g->get_input_pin("wide"));
    expect_array_refusal(f.g, "position width");
  }
  {
    auto f = fresh();
    f.redrive("addr", 0, f.konst(-1));
    expect_array_refusal(f.g, "constant address is negative");
  }
  {
    auto f = fresh();
    f.sink("enable", 1).del_sink();
    expect_array_refusal(f.g, "has no data or no enable");
  }
  {
    auto f = fresh();
    auto own = f.mem.create_driver_pin(livehd::graph_util::memory_read_output(2, 0));
    set_bits(own, 0);
    f.redrive("din", 1, own);
    expect_array_refusal(f.g, "own output, which has no declared width");
  }
  {
    auto f = fresh();
    f.redrive("update", 0, signed_copy(f, f.g->get_input_pin("upd"), 32));
    expect_array_refusal(f.g, "`update` bus is signed");
  }
  {
    auto f = fresh();
    f.redrive("update", 0, f.g->get_input_pin("upd40"));
    expect_array_refusal(f.g, "wider than the array");
  }
  {
    auto f = fresh(15, false);
    f.konst(-1).connect_sink(f.sink("initial", 0));
    expect_array_refusal(f.g, "`initial` contents are not");
  }
  {
    auto f = fresh(15, false);
    f.redrive("initial", 0, f.g->get_input_pin("upd"));
    expect_array_refusal(f.g, "runtime value");
  }
  {
    auto f = fresh();
    livehd::graph_util::set_sbits(f.mem.create_driver_pin(Ntype::Memory_readall_pid), 32);
    expect_array_refusal(f.g, "read_all output is signed");
  }
  {
    auto f = fresh();
    set_bits(f.mem.create_driver_pin(Ntype::Memory_readall_pid), 16);
    expect_array_refusal(f.g, "read_all output is narrower");
  }
}
}  // namespace
}  // namespace lean_export
