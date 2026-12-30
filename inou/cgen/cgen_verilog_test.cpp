// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "cgen_verilog.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <tuple>
#include <utility>

#include "cell.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "inou_cgen.hpp"
#include "node_util.hpp"
#include "pass.hpp"

namespace {
namespace gu = livehd::graph_util;

TEST(CgenVerilog, CollidingOutputFilesFailBeforeEmission) {
  const std::string directory = "verilog_collisions";
  auto& library = livehd::Hhds_graph_library::instance("lgdb_" + directory);
  Eprp_var design;
  for (const char* name : {"nested/adder", "nested_adder"}) {
    auto io = library.create_io(name);
    ASSERT_NE(io, nullptr);
    design.add(io->create_graph());
  }
  ASSERT_EQ(design.graphs.size(), 2);
  std::filesystem::create_directories(directory);
  Inou_cgen::setup();
  try {
    Pass::eprp.run_method_now("inou.cgen.verilog", design,
                              {
                                  {"odir", directory}
    });
    ADD_FAILURE() << "expected a filename collision";
  } catch (const std::runtime_error& error) {
    EXPECT_NE(std::string_view(error.what()).find("both map to `nested_adder.v`"), std::string_view::npos) << error.what();
  }
  EXPECT_TRUE(design.emitted_files.empty());
  EXPECT_TRUE(std::filesystem::is_empty(directory));
}

TEST(CgenVerilog, UnknownMuxArmIsNotHighImpedance) {
  const std::string name = "unknown_mux";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("sel", 1);
  io->set_bits("sel", 1);
  io->add_output("y", 2);
  io->set_bits("y", 4);
  auto graph = io->create_graph();
  auto mux = gu::create_typed_node(*graph, Ntype_op::Mux);
  gu::set_ubits(graph->get_input_pin("sel"), 1);
  gu::setup_sink_pid(mux, 0).connect_driver(graph->get_input_pin("sel"));
  gu::setup_sink_pid(mux, 1).connect_driver(gu::create_const(*graph, *Dlop::from_pyrope("0sb?")));
  gu::setup_sink_pid(mux, 2).connect_driver(gu::create_const(*graph, *Dlop::create_integer(3)));
  gu::set_sbits(mux.create_driver_pin(0), 4);
  mux.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  EXPECT_EQ(verilog.find("b?"), std::string::npos) << verilog;
  EXPECT_NE(verilog.find("bx"), std::string::npos) << verilog;
}

// A negative constant past 64 bits used to print its magnitude alone, which reads back as the positive one.
TEST(CgenVerilog, WideNegativeConstantKeepsItsSign) {
  const std::string name = "wide_negative";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("sel", 1);
  io->set_bits("sel", 1);
  io->add_output("y", 2);
  io->set_bits("y", 80);
  auto graph = io->create_graph();
  auto mux = gu::create_typed_node(*graph, Ntype_op::Mux);
  gu::set_ubits(graph->get_input_pin("sel"), 1);
  gu::setup_sink_pid(mux, 0).connect_driver(graph->get_input_pin("sel"));
  gu::setup_sink_pid(mux, 1).connect_driver(gu::create_const(*graph, *Dlop::create_integer(3)));
  gu::setup_sink_pid(mux, 2).connect_driver(gu::create_const(*graph, *Dlop::from_pyrope("-0x10000000000000006")));
  gu::set_sbits(mux.create_driver_pin(0), 80);
  mux.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  EXPECT_NE(verilog.find("66'sb10" + std::string(61, '1') + "010"), std::string::npos) << verilog;
}

TEST(CgenVerilog, StructuralWiringUsesPlainVerilogAndExplicitWidths) {
  const std::string name = "structural_wiring";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("s", 1);
  io->add_input("u", 2);
  io->set_bits("s", 3);
  io->set_bits("u", 3);
  io->set_unsign("u", true);
  int port = 3;
  for (const char* output : {"sx", "ux", "slice", "joined", "negative"}) {
    io->add_output(output, port++);
    io->set_bits(output, 8);
    io->set_unsign(output, true);
  }
  auto graph = io->create_graph();
  gu::set_sbits(graph->get_input_pin("s"), 3);
  gu::set_ubits(graph->get_input_pin("u"), 3);
  auto sx = gu::create_typed_node(*graph, Ntype_op::Sext, 8);
  graph->get_input_pin("s").connect_sink(gu::setup_sink_pid(sx, 0));
  gu::create_const(*graph, *Dlop::create_integer(3)).connect_sink(gu::setup_sink_pid(sx, 1));
  sx.create_driver_pin(0).connect_sink(graph->get_output_pin("sx"));
  for (const auto& [source, output, low] : {
           std::tuple{"u",    "ux", 0},
           std::tuple{"s", "slice", 2}
  }) {
    auto mask = gu::create_typed_node(*graph, Ntype_op::Get_mask, 8);
    graph->get_input_pin(source).connect_sink(gu::setup_sink_pid(mask, 0));
    gu::connect_bit_range(mask, low, low + 8);
    gu::set_ubits(mask.create_driver_pin(0), 8);
    mask.create_driver_pin(0).connect_sink(graph->get_output_pin(output));
  }
  auto concat = gu::create_typed_node(*graph, Ntype_op::Concat, 8);
  graph->get_input_pin("s").connect_sink(gu::setup_sink_pid(concat, 0));
  gu::create_const(*graph, *Dlop::create_integer(4)).connect_sink(gu::setup_sink_pid(concat, 1));
  graph->get_input_pin("u").connect_sink(gu::setup_sink_pid(concat, 2));
  gu::create_const(*graph, *Dlop::create_integer(4)).connect_sink(gu::setup_sink_pid(concat, 3));
  gu::set_ubits(concat.create_driver_pin(0), 8);
  concat.create_driver_pin(0).connect_sink(graph->get_output_pin("joined"));
  gu::create_const(*graph, *Dlop::create_integer(-6)).connect_sink(graph->get_output_pin("negative"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  livehd::Hhds_graph_library::save("lgdb_" + name);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  for (const char* syntax : {"always", " reg ", "signed", "$signed", "$unsigned", "'sb", "'sh"}) {
    EXPECT_EQ(verilog.find(syntax), std::string::npos) << syntax << "\n" << verilog;
  }
  EXPECT_NE(verilog.find("assign "), std::string::npos);
}

// A constant shift (pass.abc's single-shift rewrite leaves one as a typed node in
// a mapped region) is wiring: the netlist stays structural -- no always_comb/reg,
// which OpenSTA rejects -- and the bits land where the shift puts them.
TEST(CgenVerilog, StructuralConstantShiftsAreWiring) {
  const std::string name = "structural_shift";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("u", 1);
  io->set_bits("u", 4);
  io->set_unsign("u", true);
  io->add_input("s", 2);
  io->set_bits("s", 4);
  io->add_output("left", 3);
  io->set_bits("left", 6);
  io->set_unsign("left", true);
  io->add_output("right", 4);
  io->set_bits("right", 4);
  io->set_unsign("right", true);
  auto graph = io->create_graph();
  gu::set_ubits(graph->get_input_pin("u"), 4);
  gu::set_sbits(graph->get_input_pin("s"), 4);
  auto shl = gu::create_typed_node(*graph, Ntype_op::SHL);
  graph->get_input_pin("u").connect_sink(gu::setup_sink_by_name(shl, "a"));
  gu::create_const(*graph, *Dlop::create_integer(2)).connect_sink(gu::setup_sink_by_name(shl, "b"));
  gu::set_ubits(shl.create_driver_pin(0), 6);
  shl.create_driver_pin(0).connect_sink(graph->get_output_pin("left"));
  auto sra = gu::create_typed_node(*graph, Ntype_op::SRA);
  graph->get_input_pin("s").connect_sink(gu::setup_sink_by_name(sra, "a"));
  gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(sra, "b"));
  gu::set_sbits(sra.create_driver_pin(0), 4);
  sra.create_driver_pin(0).connect_sink(graph->get_output_pin("right"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  for (const char* syntax : {"always", " reg ", "<<", ">>"}) {
    EXPECT_EQ(verilog.find(syntax), std::string::npos) << syntax << "\n" << verilog;
  }
  // u << 2 into 6 bits: {u[3],u[2],u[1],u[0],0,0}; s >>> 1 (signed): {s[3],s[3],s[2],s[1]}.
  EXPECT_NE(verilog.find("{u[3],u[2],u[1],u[0],1'b0,1'b0}"), std::string::npos) << verilog;
  EXPECT_NE(verilog.find("{s[3],s[3],s[2],s[1]}"), std::string::npos) << verilog;
}

// Other drivers for some bits of a bus, as a buffer tree on these bits leaves them, are wiring too. The updates that only the next
// one reads are one assignment.
TEST(CgenVerilog, StructuralBusUpdatesAreWiring) {
  const std::string name = "structural_update";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  int port = 1;
  for (const auto& [input, bits] : {
           std::pair{   "bus", 4},
           std::pair{   "low", 1},
           std::pair{  "high", 2},
           std::pair{"narrow", 2}
  }) {
    io->add_input(input, port++);
    io->set_bits(input, bits);
    io->set_unsign(input, true);
  }
  io->add_input("s", port++);
  io->set_bits("s", 2);
  for (const auto& [output, bits] : {
           std::pair{ "both", 4},
           std::pair{"first", 4},
           std::pair{ "wide", 6},
           std::pair{ "sign", 4}
  }) {
    io->add_output(output, port++);
    io->set_bits(output, bits);
    io->set_unsign(output, true);
  }
  auto graph = io->create_graph();
  for (const auto& [input, bits] : {
           std::pair{   "bus", 4},
           std::pair{   "low", 1},
           std::pair{  "high", 2},
           std::pair{"narrow", 2}
  }) {
    gu::set_ubits(graph->get_input_pin(input), bits);
  }
  gu::set_sbits(graph->get_input_pin("s"), 2);
  const auto update = [&](const hhds::Pin_class& bus, const char* value, int lo, int hi, int bits) {
    auto pin = gu::create_set_mask(*graph, bus, graph->get_input_pin(value), lo, hi).create_driver_pin(0);
    gu::set_ubits(pin, bits);
    return pin;
  };
  // Three updates in a row, the last one over a bit of the first. Then one that has a reader of its own before the next.
  auto bus = update(update(update(graph->get_input_pin("bus"), "low", 0, 1, 4), "high", 1, 3, 4), "high", 0, 1, 4);
  bus.connect_sink(graph->get_output_pin("both"));
  auto first = update(graph->get_input_pin("bus"), "low", 3, 4, 4);
  first.connect_sink(graph->get_output_pin("first"));
  // The base is narrower than the result, and a signed value fills its range with its sign.
  auto wide = update(update(graph->get_input_pin("narrow"), "low", 1, 2, 2), "low", 4, 5, 6);
  wide.connect_sink(graph->get_output_pin("wide"));
  update(first, "s", 0, 3, 4).connect_sink(graph->get_output_pin("sign"));
  update(first, "low", 0, 1, 4);  // nothing reads this one
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  for (const char* syntax : {"always", "reg ", "signed"}) {
    EXPECT_EQ(verilog.find(syntax), std::string::npos) << syntax << "\n" << verilog;
  }
  for (const char* value :
       {"= {bus[3],high[1],high[0],high[0]};", "= {low,bus[2],bus[1],bus[0]};", "= {1'b0,low,1'b0,1'b0,low,narrow[0]};", ",s[1],s[1],s[0]};"}) {
    EXPECT_NE(verilog.find(value), std::string::npos) << value << "\n" << verilog;
  }
  EXPECT_EQ(std::ranges::count(verilog, '{'), 4) << verilog;
}

// STA does not apply Verilog's implicit extension at Liberty instance ports.
TEST(CgenVerilog, StructuralInstanceInputsExtendToDeclaredWidth) {
  const std::string name = "structural_port_width";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto cell = lib.create_io("wide_cell");
  cell->add_input("A", 1);
  cell->set_bits("A", 8);
  cell->set_unsign("A", true);
  cell->add_output("Y", 2);
  cell->set_bits("Y", 1);
  auto io = lib.create_io(name);
  io->add_input("u", 1);
  io->set_bits("u", 3);
  io->set_unsign("u", true);
  io->add_output("y", 2);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto input = graph->get_input_pin("u");
  gu::set_ubits(input, 3);
  auto instance = gu::create_typed_node(*graph, Ntype_op::Sub);
  instance.set_subnode(cell);
  input.connect_sink(instance.create_sink_pin("A"));
  auto output = instance.create_driver_pin("Y");
  gu::set_ubits(output, 1);
  output.connect_sink(graph->get_output_pin("y"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream file(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  EXPECT_NE(verilog.find(".A({5'b0,u})"), std::string::npos) << verilog;
  EXPECT_EQ(verilog.find(".A(u)"), std::string::npos) << verilog;
}

// A wiring node named after the output port it drives must not alias the port
// when its own width differs, and a graph-IO pin without a `bits` attr is sliced
// with its GraphIO width.
TEST(CgenVerilog, StructuralWiringNamedDriverAndAttrlessIoWidth) {
  const std::string name = "structural_named";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("a", 1);
  io->set_bits("a", 4);
  io->set_unsign("a", true);
  io->add_output("o", 2);
  io->set_bits("o", 8);
  io->set_unsign("o", true);
  auto graph = io->create_graph();
  auto mask = gu::create_typed_node(*graph, Ntype_op::Get_mask, 3);
  graph->get_input_pin("a").connect_sink(gu::setup_sink_pid(mask, 0));
  gu::connect_bit_range(mask, 1, 4);
  gu::set_ubits(mask.create_driver_pin(0), 3);
  gu::set_pin_name(mask.create_driver_pin(0), "o");
  mask.create_driver_pin(0).connect_sink(graph->get_output_pin("o"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  livehd::Hhds_graph_library::save("lgdb_" + name);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  size_t assigns = 0;
  for (auto pos = verilog.find("assign o "); pos != std::string::npos; pos = verilog.find("assign o ", pos + 1)) {
    ++assigns;
  }
  EXPECT_EQ(assigns, 1u) << verilog;
  EXPECT_NE(verilog.find("wire [2:0] o_"), std::string::npos) << verilog;
  // Bits 1..3 of the 4-bit input, not a 1-bit view of it.
  EXPECT_NE(verilog.find("a[3]"), std::string::npos) << verilog;
}

// The companion CLI check proves this emitted module against a hand-written
// all-equal reference. Include every operand order and mixed signed widths:
// (a == b) == c is neither all-equal nor permutation invariant.
TEST(CgenVerilog, VariadicEqualityIncludesEveryOperand) {
  const std::string name = "eq_variadic";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  for (int i = 0; i < 3; ++i) {
    const auto input = std::string(1, 'a' + i);
    io->add_input(input, i + 1);
    io->set_bits(input, i == 1 ? 128 : i == 2 ? 3 : 2);
    io->set_unsign(input, i == 1);
  }
  for (int i = 0; i < 9; ++i) {
    auto output = "eq" + std::to_string(i);
    io->add_output(output, i + 4);
    io->set_bits(output, 1);
    io->set_unsign(output, true);
  }
  auto graph = io->create_graph();
  gu::set_sbits(graph->get_input_pin("a"), 2);
  gu::set_ubits(graph->get_input_pin("b"), 128);
  gu::set_sbits(graph->get_input_pin("c"), 3);
  std::array<int, 3> order{0, 1, 2};
  int output = 0;
  do {
    auto eq = gu::create_typed_node(*graph, Ntype_op::EQ);
    for (auto i : order) {
      gu::setup_sink_pid(eq, 0).connect_driver(graph->get_input_pin(std::string(1, 'a' + i)));
    }
    gu::set_ubits(eq.create_driver_pin(0), 1);
    eq.create_driver_pin(0).connect_sink(graph->get_output_pin("eq" + std::to_string(output++)));
  } while (std::next_permutation(order.begin(), order.end()));
  for (auto op : {Ntype_op::LT, Ntype_op::GT, Ntype_op::EQ}) {
    auto comparison = gu::create_typed_node(*graph, op);
    gu::setup_sink_pid(comparison, 0).connect_driver(graph->get_input_pin("a"));
    gu::setup_sink_pid(comparison, op == Ntype_op::EQ ? 0 : 1).connect_driver(graph->get_input_pin("b"));
    if (op != Ntype_op::EQ) {
      gu::setup_sink_pid(comparison, 0).connect_driver(graph->get_input_pin("c"));
    }
    gu::set_ubits(comparison.create_driver_pin(0), 1);
    comparison.create_driver_pin(0).connect_sink(graph->get_output_pin("eq" + std::to_string(output++)));
  }
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  livehd::Hhds_graph_library::save("lgdb_" + name);
  EXPECT_TRUE(std::filesystem::exists(name + "/" + name + ".v"));
}

// `s - 6` in two bits spells the 6 as `2'h2`, which holds at two bits only: the
// text needs a cast when it is an operand of the 8-bit sum.
TEST(CgenVerilog, SumWithACutConstantKeepsItsWidth) {
  const std::string name = "sum_cut_constant";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("s", 1);
  io->set_bits("s", 4);
  io->set_unsign("s", true);
  io->add_input("k", 2);
  io->set_bits("k", 7);
  io->set_unsign("k", true);
  io->add_output("o", 3);
  io->set_bits("o", 8);
  io->set_unsign("o", true);
  auto graph = io->create_graph();
  gu::set_ubits(graph->get_input_pin("s"), 4);
  gu::set_ubits(graph->get_input_pin("k"), 7);
  auto diff = gu::create_typed_node(*graph, Ntype_op::Sum);
  gu::setup_sink_by_name(diff, "as").connect_driver(graph->get_input_pin("s"));
  gu::setup_sink_by_name(diff, "bs").connect_driver(gu::create_const(*graph, *Dlop::create_integer(6)));
  gu::set_ubits(diff.create_driver_pin(0), 2);
  auto sum = gu::create_typed_node(*graph, Ntype_op::Sum);
  gu::setup_sink_by_name(sum, "as").connect_driver(diff.create_driver_pin(0));
  gu::setup_sink_by_name(sum, "as").connect_driver(graph->get_input_pin("k"));
  gu::set_ubits(sum.create_driver_pin(0), 8);
  sum.create_driver_pin(0).connect_sink(graph->get_output_pin("o"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream file(name + "/" + name + ".v");
  const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  EXPECT_NE(text.find("$unsigned(2'("), std::string::npos) << text;
}

// Named nodes and identity masks both bypass ordinary temporary declarations.
// The cycle must survive as nets rather than recursively expanding expressions.
TEST(CgenVerilog, CyclicExpressionsRetainNets) {
  for (int variant : {0, 1, 2}) {
    const bool identity_mask = variant == 1;
    const bool shifts = variant == 2;
    const std::string name = identity_mask ? "cycle_mask" : shifts ? "cycle_shift" : "cycle_named";
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
    auto io = lib.create_io(name);
    io->add_output("out", 0);
    io->set_bits("out", 8);
    auto graph = io->create_graph();
    auto a = gu::create_typed_node(*graph, shifts ? Ntype_op::SRA : Ntype_op::Not);
    auto b = gu::create_typed_node(*graph, identity_mask ? Ntype_op::Get_mask : shifts ? Ntype_op::SRA : Ntype_op::Not);
    a.set_name("feedback_a");
    b.set_name("feedback_b");
    auto ap = a.create_driver_pin(0);
    auto bp = b.create_driver_pin(0);
    gu::set_bits(ap, 8);
    gu::set_bits(bp, 8);
    gu::set_unsign(ap);
    gu::set_unsign(bp);
    ap.connect_sink(b.create_sink_pin(0));
    bp.connect_sink(a.create_sink_pin(0));
    bp.connect_sink(graph->get_output_pin("out"));
    if (identity_mask) {
      livehd::graph_util::connect_bit_range(b, 0, 8);
    }
    if (shifts) {
      auto amount = gu::create_const(*graph, *Dlop::create_integer(1));
      amount.connect_sink(a.create_sink_pin(1));
      amount.connect_sink(b.create_sink_pin(1));
    }
    std::filesystem::create_directories(name);
    Cgen_verilog emitter(name);
    emitter.do_from_graph(graph);
    std::ifstream input(name + "/" + name + ".v");
    const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
    EXPECT_NE(verilog.find("endmodule"), std::string::npos);
    EXPECT_EQ(verilog.find("cgen-miss"), std::string::npos);
    EXPECT_NE(verilog.find("feedback_a"), std::string::npos);
    EXPECT_NE(verilog.find("feedback_b"), std::string::npos);
    EXPECT_LT(verilog.size(), 4096);
  }
}

TEST(CgenVerilog, WideReductionHasBoundedLines) {
  const std::string name = "wide_reduction";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  constexpr int n = 1024;
  for (int i = 0; i < n; ++i) {
    const auto pin = "candidate_" + std::to_string(i);
    io->add_input(pin, i + 1);
    io->set_bits(pin, 1);
    io->set_unsign(pin, true);
  }
  io->add_output("out", n + 1);
  io->set_bits("out", 1);
  io->set_unsign("out", true);
  auto graph = io->create_graph();
  auto gate = gu::create_typed_node(*graph, Ntype_op::Or);
  for (int i = 0; i < n; ++i) {
    auto pin = graph->get_input_pin("candidate_" + std::to_string(i));
    gu::set_ubits(pin, 1);
    gu::setup_sink_pid(gate, 0).connect_driver(pin);
  }
  gu::set_ubits(gate.create_driver_pin(0), 1);
  gate.create_driver_pin(0).connect_sink(graph->get_output_pin("out"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  ASSERT_TRUE(input.good());
  size_t operators = 0;
  for (std::string line; std::getline(input, line);) {
    EXPECT_LT(line.size(), 4200U);
    operators += std::count(line.begin(), line.end(), '|');
  }
  EXPECT_EQ(operators, n - 1);
}

// A chain of two-reader bitwise cells: or_k = (or_{k-1} & y) | x also drives
// output o_k, the shape a rolled loop's runtime-position bit writes produce
// (each write's Or feeds the next write's shift and its low-part And). Every Or
// is inlined at both readers, so without a bound on duplicated text each o_k
// re-spelled the whole chain below it and the module grew quadratically.
TEST(CgenVerilog, DuplicatedInlineChainStaysLinear) {
  const auto emit = [](int k) {
    const std::string name = "dup_chain_" + std::to_string(k);
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
    auto io = lib.create_io(name);
    for (const char* input : {"x", "y"}) {
      io->add_input(input, input[0] == 'x' ? 1 : 2);
      io->set_bits(input, 8);
      io->set_unsign(input, true);
    }
    for (int i = 0; i < k; ++i) {
      const auto output = "o" + std::to_string(i);
      io->add_output(output, 3 + i);
      io->set_bits(output, 8);
      io->set_unsign(output, true);
    }
    auto graph = io->create_graph();
    gu::set_ubits(graph->get_input_pin("x"), 8);
    gu::set_ubits(graph->get_input_pin("y"), 8);
    auto prev = graph->get_input_pin("x");
    for (int i = 0; i < k; ++i) {
      auto low = gu::create_typed_node(*graph, Ntype_op::And);
      gu::setup_sink_pid(low, 0).connect_driver(prev);
      gu::setup_sink_pid(low, 0).connect_driver(graph->get_input_pin("y"));
      gu::set_ubits(low.create_driver_pin(0), 8);
      auto merged = gu::create_typed_node(*graph, Ntype_op::Or);
      gu::setup_sink_pid(merged, 0).connect_driver(low.create_driver_pin(0));
      gu::setup_sink_pid(merged, 0).connect_driver(graph->get_input_pin("x"));
      gu::set_ubits(merged.create_driver_pin(0), 8);
      merged.create_driver_pin(0).connect_sink(graph->get_output_pin("o" + std::to_string(i)));
      prev = merged.create_driver_pin(0);
    }
    std::filesystem::create_directories(name);
    Cgen_verilog{name}.do_from_graph(graph);
    std::ifstream input(name + "/" + name + ".v");
    return std::string{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  };
  const auto small = emit(100);
  const auto large = emit(400);
  EXPECT_NE(large.find("endmodule"), std::string::npos);
  EXPECT_EQ(large.find("cgen-miss"), std::string::npos);
  // 4x the cells: linear text grows ~4x, the quadratic re-spelling ~16x.
  EXPECT_LT(large.size(), small.size() * 6) << "small=" << small.size() << " large=" << large.size();
}

// A memory whose read ports DISAGREE on timing has no scalar `type`, and this
// emitter picks its memory model from exactly that field. Before the guard, the
// mixed sentinel matched neither admitted type and fell through to the ARRAY
// path: a stateless combinational lookup, with the synchronous read registers
// gone and the write folded into an always_comb. Wrong Verilog, emitted
// silently.
//
// There is no RTL route to this shape -- the reader's script runs
// `memory -nomap -nordff`, so a synchronous read port is never formed -- so the
// graph is built by hand. That is the only way the guard is ever executed.
TEST(CgenVerilog, MixedReadTimingMemoryIsRefused) {
  const std::string name = "mixed_read_timing_mem";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  int port = 0;
  for (const char* n : {"clk", "we"}) {
    io->add_input(n, port++);
    io->set_bits(n, 1);
    io->set_unsign(n, true);
  }
  for (const char* n : {"wa", "ra0", "ra1"}) {
    io->add_input(n, port++);
    io->set_bits(n, 2);
    io->set_unsign(n, true);
  }
  io->add_input("din", port++);
  io->set_bits("din", 8);
  io->set_unsign("din", true);
  for (const char* n : {"dout0", "dout1"}) {
    io->add_output(n, port++);
    io->set_bits(n, 8);
    io->set_unsign(n, true);
  }
  auto graph = io->create_graph();
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  auto konst = [&](int64_t v) { return gu::create_const(*graph, *Dlop::create_integer(v)); };
  auto pin = [&](const char* n, int idx) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + idx * stride); };
  konst(8).connect_sink(pin("bits", 0));
  konst(4).connect_sink(pin("size", 0));
  konst(0).connect_sink(pin("fwd", 0));
  konst(1).connect_sink(pin("wensize", 0));
  konst(1).connect_sink(pin("posclk", 0));
  konst(Ntype::Memory_type_mixed).connect_sink(pin("type", 0));
  // write port 0
  graph->get_input_pin("wa").connect_sink(pin("addr", 0));
  graph->get_input_pin("din").connect_sink(pin("din", 0));
  graph->get_input_pin("we").connect_sink(pin("enable", 0));
  graph->get_input_pin("clk").connect_sink(pin("clock_pin", 0));
  konst(Ntype::Memory_rdport_write).connect_sink(pin("rdport", 0));
  // read port 1 SYNCHRONOUS, read port 2 ASYNCHRONOUS -- the disagreement
  const int64_t timing[] = {Ntype::Memory_rdport_sync, Ntype::Memory_rdport_async};
  for (int r = 0; r < 2; ++r) {
    graph->get_input_pin(r == 0 ? "ra0" : "ra1").connect_sink(pin("addr", 1 + r));
    konst(1).connect_sink(pin("enable", 1 + r));
    graph->get_input_pin("clk").connect_sink(pin("clock_pin", 1 + r));
    konst(timing[r]).connect_sink(pin("rdport", 1 + r));
    auto dout = mem.create_driver_pin(1 + r);
    gu::set_ubits(dout, 8);
    dout.connect_sink(graph->get_output_pin(r == 0 ? "dout0" : "dout1"));
  }
  std::filesystem::create_directories(name);
  EXPECT_THROW(Cgen_verilog{name}.do_from_graph(graph), std::runtime_error) << "a mixed-timing memory must be refused, not emitted as a combinational array";
}

TEST(CgenVerilog, AsyncReadClockDoesNotSplitWriteDomain) {
  for (const auto& [distinct_write_clock, shared_clock_on_read] : {
           std::tuple{false, false},
           std::tuple{ true, false},
           std::tuple{false,  true}
  }) {
    SCOPED_TRACE(distinct_write_clock);
    SCOPED_TRACE(shared_clock_on_read);
    const std::string name = distinct_write_clock   ? "async_read_two_write_clocks"
                             : shared_clock_on_read ? "async_read_carries_array_clock"
                                                    : "async_read_shared_write_clock";
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
    auto io = lib.create_io(name);
    int port = 0;
    for (const auto& [input, bits] : {
             std::tuple{ "clk", 1},
             std::tuple{"clk2", 1},
             std::tuple{  "we", 1},
             std::tuple{  "wa", 2},
             std::tuple{  "ra", 2},
             std::tuple{ "din", 8}
    }) {
      io->add_input(input, port++);
      io->set_bits(input, bits);
      io->set_unsign(input, true);
    }
    io->add_output("dout", port++);
    io->set_bits("dout", 8);
    io->set_unsign("dout", true);
    auto graph = io->create_graph();
    auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
    const int stride = static_cast<int>(Ntype::Memory_port_stride);
    auto konst = [&](int64_t v) { return gu::create_const(*graph, *Dlop::create_integer(v)); };
    auto pin = [&](const char* n, int idx) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + idx * stride); };
    for (const auto& [field, value] : {
             std::tuple{   "bits", 8},
             std::tuple{   "size", 4},
             std::tuple{"wensize", 1},
             std::tuple{    "fwd", 0},
             std::tuple{ "posclk", 1},
             std::tuple{   "type", 0}
    }) {
      konst(value).connect_sink(pin(field, 0));
    }
    // Put the async read first: its unused clock must neither become the base
    // nor turn two writes on clk into separately scheduled write processes.
    graph->get_input_pin("ra").connect_sink(pin("addr", 0));
    konst(1).connect_sink(pin("enable", 0));
    if (shared_clock_on_read) {
      graph->get_input_pin("clk").connect_sink(pin("clock_pin", 0));
    } else {
      konst(0).connect_sink(pin("clock_pin", 0));
    }
    konst(Ntype::Memory_rdport_async).connect_sink(pin("rdport", 0));
    auto dout = mem.create_driver_pin(0);
    gu::set_ubits(dout, 8);
    dout.connect_sink(graph->get_output_pin("dout"));
    for (int w = 1; w <= 2; ++w) {
      graph->get_input_pin("wa").connect_sink(pin("addr", w));
      graph->get_input_pin("din").connect_sink(pin("din", w));
      graph->get_input_pin("we").connect_sink(pin("enable", w));
      if (!shared_clock_on_read) {
        graph->get_input_pin(distinct_write_clock && w == 2 ? "clk2" : "clk").connect_sink(pin("clock_pin", w));
      }
      konst(Ntype::Memory_rdport_write).connect_sink(pin("rdport", w));
    }
    std::filesystem::create_directories(name);
    ASSERT_NO_THROW(Cgen_verilog{name}.do_from_graph(graph));
    std::ifstream input(name + "/" + name + ".v");
    const std::string text{std::istreambuf_iterator<char>(input), {}};
    ASSERT_FALSE(text.empty());
    EXPECT_EQ(text.find("cgen_memory_multiclock_") != std::string::npos, distinct_write_clock);
  }
}

// Two writes of one process on one clock and a third on another: the last write of the process wins, so its ports share a block.
TEST(CgenVerilog, WritePortsOfOneClockShareABlock) {
  const std::string name = "write_ports_of_one_clock";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  int port = 1;
  for (const auto& [input, bits] : {
           std::tuple{"clk", 1},
           std::tuple{"ck2", 1},
           std::tuple{ "ra", 2},
           std::tuple{"din", 8}
  }) {
    io->add_input(input, port++);
    io->set_bits(input, bits);
    io->set_unsign(input, true);
  }
  io->add_output("dout", port++);
  io->set_bits("dout", 8);
  io->set_unsign("dout", true);
  auto graph = io->create_graph();
  auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  const int stride = static_cast<int>(Ntype::Memory_port_stride);
  auto konst = [&](int64_t v) { return gu::create_const(*graph, *Dlop::create_integer(v)); };
  auto pin = [&](const char* n, int idx) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + idx * stride); };
  for (const auto& [field, value] : {
           std::tuple{   "bits", 8},
           std::tuple{   "size", 4},
           std::tuple{"wensize", 1},
           std::tuple{    "fwd", 0},
           std::tuple{ "posclk", 1},
           std::tuple{   "type", 0}
  }) {
    konst(value).connect_sink(pin(field, 0));
  }
  graph->get_input_pin("ra").connect_sink(pin("addr", 0));
  konst(1).connect_sink(pin("enable", 0));
  konst(0).connect_sink(pin("clock_pin", 0));
  konst(Ntype::Memory_rdport_async).connect_sink(pin("rdport", 0));
  auto dout = mem.create_driver_pin(0);
  gu::set_ubits(dout, 8);
  dout.connect_sink(graph->get_output_pin("dout"));
  for (int w = 1; w <= 3; ++w) {
    graph->get_input_pin("ra").connect_sink(pin("addr", w));
    graph->get_input_pin("din").connect_sink(pin("din", w));
    konst(1).connect_sink(pin("enable", w));
    graph->get_input_pin(w == 1 ? "clk" : "ck2").connect_sink(pin("clock_pin", w));
    konst(Ntype::Memory_rdport_write).connect_sink(pin("rdport", w));
  }
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string text{std::istreambuf_iterator<char>(input), {}};
  EXPECT_NE(text.find("_ck0_1x2"), std::string::npos) << text;
  size_t blocks = 0;
  for (auto pos = text.find("always @(posedge wr_clock_"); pos != std::string::npos; pos = text.find("always @(posedge wr_clock_", pos + 1)) {
    ++blocks;
  }
  EXPECT_EQ(blocks, 2u) << text;
  EXPECT_EQ(text.find("always @(posedge wr_clock_2"), std::string::npos) << text;
}

// `(8'h80 >> i) == 8'h80`: the constant prints as a signed literal, so the size cast of the shift alone reads 128 as -128.
TEST(CgenVerilog, ComparedUnsignedExpressionsReadUnsigned) {
  const std::string name = "compared_unsigned";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("i", 1);
  io->set_bits("i", 3);
  io->set_unsign("i", true);
  auto graph = io->create_graph();
  gu::set_ubits(graph->get_input_pin("i"), 3);
  int port = 2;
  for (const auto op : {Ntype_op::EQ, Ntype_op::LT, Ntype_op::GT}) {
    const std::string output = "o" + std::to_string(port);
    io->add_output(output, port++);
    io->set_bits(output, 1);
    io->set_unsign(output, true);
    auto shift = gu::create_typed_node(*graph, Ntype_op::SRA);
    gu::setup_sink_by_name(shift, "a").connect_driver(gu::create_const(*graph, *Dlop::create_integer(128)));
    gu::setup_sink_by_name(shift, "b").connect_driver(graph->get_input_pin("i"));
    gu::set_ubits(shift.create_driver_pin(0), 8);
    auto compare = gu::create_typed_node(*graph, op);
    gu::setup_sink_pid(compare, 0).connect_driver(shift.create_driver_pin(0));
    gu::setup_sink_pid(compare, op == Ntype_op::EQ ? 0 : 1).connect_driver(gu::create_const(*graph, *Dlop::create_integer(op == Ntype_op::EQ ? 128 : 100)));
    gu::set_ubits(compare.create_driver_pin(0), 1);
    compare.create_driver_pin(0).connect_sink(graph->get_output_pin(output));
  }
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string text{std::istreambuf_iterator<char>(input), {}};
  size_t sized = 0;
  size_t unsign = 0;
  for (auto pos = text.find("8'("); pos != std::string::npos; pos = text.find("8'(", pos + 1)) {
    ++sized;
    unsign += pos >= 10 && text.compare(pos - 10, 10, "$unsigned(") == 0 ? 1 : 0;
  }
  EXPECT_EQ(sized, 3u) << text;
  EXPECT_EQ(unsign, sized) << text;
}

// yosys keeps a constant shift amount in 32 bits and reads 2^32 - 2 as -2.
TEST(CgenVerilog, AShiftPastTheOperandIsSpelledAsItsWidth) {
  const std::string name = "shift_past_the_operand";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("a", 1);
  io->set_bits("a", 5);
  io->add_output("o", 2);
  io->set_bits("o", 5);
  auto graph = io->create_graph();
  gu::set_sbits(graph->get_input_pin("a"), 5);
  auto shift = gu::create_typed_node(*graph, Ntype_op::SRA);
  gu::setup_sink_by_name(shift, "a").connect_driver(graph->get_input_pin("a"));
  gu::setup_sink_by_name(shift, "b").connect_driver(gu::create_const(*graph, *Dlop::create_integer(4294967294)));
  gu::set_sbits(shift.create_driver_pin(0), 5);
  shift.create_driver_pin(0).connect_sink(graph->get_output_pin("o"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string text{std::istreambuf_iterator<char>(input), {}};
  EXPECT_NE(text.find(">>> 5"), std::string::npos) << text;
  EXPECT_EQ(text.find("fffffffe"), std::string::npos) << text;
}

TEST(CgenVerilog, AMalformedBitRangeIsRefused) {
  const std::string name = "malformed_range";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("a", 1);
  io->set_bits("a", 8);
  io->add_output("o", 2);
  io->set_bits("o", 8);
  auto graph = io->create_graph();
  gu::set_sbits(graph->get_input_pin("a"), 8);
  auto mask = gu::create_typed_node(*graph, Ntype_op::Get_mask);
  gu::setup_sink_by_name(mask, "a").connect_driver(graph->get_input_pin("a"));
  gu::setup_sink_by_name(mask, "lo").connect_driver(gu::create_const(*graph, *Dlop::create_integer(2147483640)));
  gu::setup_sink_by_name(mask, "hi").connect_driver(gu::create_const(*graph, *Dlop::create_integer(2147483648)));
  gu::set_ubits(mask.create_driver_pin(0), 8);
  mask.create_driver_pin(0).connect_sink(graph->get_output_pin("o"));
  std::filesystem::create_directories(name);
  EXPECT_THROW(Cgen_verilog{name}.do_from_graph(graph), std::runtime_error);
}

TEST(CgenVerilog, ArrayInitializationUsesLocalCounters) {
  const std::string name = "array_local_counters";
  auto& library = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = library.create_io(name);
  io->add_input("idx", 1);
  io->set_bits("idx", 2);
  io->set_unsign("idx", true);
  io->add_output("y", 2);
  io->add_output("z", 3);
  io->set_bits("y", 8);
  io->set_bits("z", 8);
  auto graph = io->create_graph();
  for (const auto* signal : {"y", "z"}) {
    auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
    auto pin = [&](const char* n) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n)); };
    auto constant = [&](int64_t v) { return gu::create_const(*graph, *Dlop::create_integer(v)); };
    constant(8).connect_sink(pin("bits"));
    constant(4).connect_sink(pin("size"));
    constant(Ntype::Memory_type_array).connect_sink(pin("type"));
    constant(Ntype::Memory_rdport_async).connect_sink(pin("rdport"));
    graph->get_input_pin("idx").connect_sink(pin("addr"));
    auto data = mem.create_driver_pin(0);
    gu::set_ubits(data, 8);
    data.connect_sink(graph->get_output_pin(signal));
  }
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), {}};
  const auto first = verilog.find("for (integer mem_loop_i");
  ASSERT_NE(first, std::string::npos) << verilog;
  EXPECT_NE(verilog.find("for (integer mem_loop_i", first + 1), std::string::npos) << verilog;
}

TEST(CgenVerilog, InterleavedArrayForwarding) {
  const std::string name = "interleaved_array_forwarding";
  auto& library = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = library.create_io(name);
  int port = 0;
  for (const auto& [input, bits] : {
           std::tuple{          "a", 2},
           std::tuple{          "b", 2},
           std::tuple{ "enable_low", 2},
           std::tuple{"enable_high", 2},
           std::tuple{        "low", 8},
           std::tuple{       "high", 8}
  }) {
    io->add_input(input, port++);
    io->set_bits(input, bits);
    io->set_unsign(input, true);
  }
  for (const auto* output : {"last_only", "both"}) {
    io->add_output(output, port++);
    io->set_bits(output, 8);
    io->set_unsign(output, true);
  }
  auto graph = io->create_graph();
  const auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
  const auto constant = [&](int64_t v) { return gu::create_const(*graph, *Dlop::create_integer(v)); };
  const auto pin = [&](const char* n, int block) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + block * Ntype::Memory_port_stride); };
  constant(8).connect_sink(pin("bits", 0));
  constant(4).connect_sink(pin("size", 0));
  constant(2).connect_sink(pin("wensize", 0));
  constant(Ntype::Memory_type_array).connect_sink(pin("type", 0));
  constant(0b1110).connect_sink(pin("fwd", 0));
  for (int write = 0; write < 2; ++write) {
    const auto block = write * 2;
    graph->get_input_pin("a").connect_sink(pin("addr", block));
    graph->get_input_pin(write == 0 ? "low" : "high").connect_sink(pin("din", block));
    graph->get_input_pin(write == 0 ? "enable_low" : "enable_high").connect_sink(pin("enable", block));
    constant(Ntype::Memory_rdport_write).connect_sink(pin("rdport", block));
  }
  for (int read = 0; read < 2; ++read) {
    const auto block = read * 2 + 1;
    graph->get_input_pin("b").connect_sink(pin("addr", block));
    constant(1).connect_sink(pin("enable", block));
    constant(Ntype::Memory_rdport_async).connect_sink(pin("rdport", block));
    const auto output = mem.create_driver_pin(2 + read);
    gu::set_ubits(output, 8);
    output.connect_sink(graph->get_output_pin(read == 0 ? "last_only" : "both"));
  }
  std::filesystem::create_directories(name);
  ASSERT_NO_THROW(Cgen_verilog{name}.do_from_graph(graph));
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), {}};
  EXPECT_NE(verilog.find("enable_high[1] &&"), std::string::npos) << verilog;
  EXPECT_NE(verilog.find("enable_low[0] &&"), std::string::npos) << verilog;
  EXPECT_NE(verilog.find("high[7:4]"), std::string::npos) << verilog;
  EXPECT_NE(verilog.find("low[3:0]"), std::string::npos) << verilog;
}

// A narrow signed value or lane enable takes its sign in the lanes above it, and
// a forwarding matrix past an unsized Verilog number is sized.
TEST(CgenVerilog, MemoryPortValuesKeepSignAndMatrixWidth) {
  for (const bool lanes : {true, false}) {
    const std::string name = lanes ? "memory_signed_lanes" : "memory_wide_matrix";
    auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
    auto io = lib.create_io(name);
    int port = 0;
    for (const auto& [input, bits] : {
             std::tuple{  "clk", 1},
             std::tuple{"clear", 1},
             std::tuple{    "a", 2},
             std::tuple{    "n", 4},
             std::tuple{   "en", 1}
    }) {
      io->add_input(input, port++);
      io->set_bits(input, bits);
      const bool is_signed = std::string_view{input} == "n" || (lanes && std::string_view{input} == "en");
      io->set_unsign(input, !is_signed);
    }
    io->add_output("q", port);
    io->set_bits("q", 8);
    auto graph = io->create_graph();
    const auto input = [&](const char* n) {
      auto p = graph->get_input_pin(n);
      gu::set_bits(p, static_cast<int>(io->get_bits(n)));
      io->is_unsign(n) ? gu::set_unsign(p) : gu::set_sign(p);
      return p;
    };
    const auto mem = gu::create_typed_node(*graph, Ntype_op::Memory);
    const auto constant = [&](int64_t v) { return gu::create_const(*graph, *Dlop::create_integer(v)); };
    const auto pin
        = [&](const char* n, int block) { return mem.create_sink_pin(Ntype::get_sink_pid(Ntype_op::Memory, n) + block * Ntype::Memory_port_stride); };
    constant(8).connect_sink(pin("bits", 0));
    constant(4).connect_sink(pin("size", 0));
    constant(lanes ? 2 : 1).connect_sink(pin("wensize", 0));
    constant(Ntype::Memory_type_async).connect_sink(pin("type", 0));
    constant(lanes ? 1 : int64_t{1} << 32).connect_sink(pin("fwd", 0));
    if (lanes) {
      input("clear").connect_sink(pin("reset", 0));  // stored in the module itself
    }
    const int reads = lanes ? 1 : 33;
    for (int block = 0; block <= reads; ++block) {
      input("a").connect_sink(pin("addr", block));
      constant(block == 0 ? Ntype::Memory_rdport_write : Ntype::Memory_rdport_async).connect_sink(pin("rdport", block));
      (block == 0 ? input("en") : constant(1)).connect_sink(pin("enable", block));
    }
    input("clk").connect_sink(pin("clock_pin", 0));
    input("n").connect_sink(pin("din", 0));
    const auto q = mem.create_driver_pin(static_cast<hhds::Port_id>(reads));
    gu::set_bits(q, 8);
    gu::set_sign(q);
    q.connect_sink(graph->get_output_pin("q"));
    std::filesystem::create_directories(name);
    ASSERT_NO_THROW(Cgen_verilog{name}.do_from_graph(graph));
    std::ifstream file(name + "/" + name + ".v");
    const std::string verilog{std::istreambuf_iterator<char>(file), {}};
    if (lanes) {
      EXPECT_NE(verilog.find("if (en) __lhdmem"), std::string::npos) << verilog;
      EXPECT_NE(verilog.find("[a][7:4] <= {4{n[3]}};"), std::string::npos) << verilog;
      EXPECT_NE(verilog.find("? {4{n[3]}} :"), std::string::npos) << verilog;
      EXPECT_EQ(verilog.find("4'b0"), std::string::npos) << verilog;
    } else {
      // The same parameterized wrapper must also elaborate at SIZE=1.
      for (const auto* address_port : {"rd_addr_32", "wr_addr_0"}) {
        EXPECT_NE(verilog.find(std::string{"input [(SIZE > 1 ? $clog2(SIZE)-1 : 0):0] "} + address_port), std::string::npos) << verilog;
      }
      EXPECT_NE(verilog.find(".FWD(33'h100000000)"), std::string::npos) << verilog;
      EXPECT_NE(verilog.find("wr_din_0({{4{n[3]}},n[3:0]})"), std::string::npos) << verilog;
    }
  }
}

// A graph-IO pin without a `bits` attr is declared with its GraphIO width also
// in procedural (non-structural) emission, and every reader that sizes an
// operand by its declaration sees that width: a packed Concat lane exactly as
// wide as the port is pasted bare (not padded as if the port were one bit),
// and a Sext that keeps fewer bits than the port selects them first.
TEST(CgenVerilog, AttrlessIoWidthInProceduralEmission) {
  const std::string name = "procedural_attrless_io";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("a", 1);
  io->set_bits("a", 2);
  io->set_unsign("a", true);
  io->add_input("b", 2);
  io->set_bits("b", 2);
  io->set_unsign("b", true);
  io->add_input("s", 3);
  io->set_bits("s", 4);
  io->add_output("joined", 4);
  io->set_bits("joined", 4);
  io->set_unsign("joined", true);
  io->add_output("sx", 5);
  io->set_bits("sx", 4);
  io->add_output("nb", 6);
  io->set_bits("nb", 2);
  io->set_unsign("nb", true);
  auto graph = io->create_graph();
  // "a" and "s" keep no pin `bits` (only their GraphIO declaration); "b" has one.
  gu::set_ubits(graph->get_input_pin("b"), 2);
  auto concat = gu::create_typed_node(*graph, Ntype_op::Concat, 4);
  graph->get_input_pin("a").connect_sink(gu::setup_sink_pid(concat, 0));
  gu::create_const(*graph, *Dlop::create_integer(2)).connect_sink(gu::setup_sink_pid(concat, 1));
  graph->get_input_pin("b").connect_sink(gu::setup_sink_pid(concat, 2));
  gu::create_const(*graph, *Dlop::create_integer(2)).connect_sink(gu::setup_sink_pid(concat, 3));
  gu::set_ubits(concat.create_driver_pin(0), 4);
  concat.create_driver_pin(0).connect_sink(graph->get_output_pin("joined"));
  auto sx = gu::create_typed_node(*graph, Ntype_op::Sext, 4);
  graph->get_input_pin("s").connect_sink(gu::setup_sink_pid(sx, 0));
  gu::create_const(*graph, *Dlop::create_integer(2)).connect_sink(gu::setup_sink_pid(sx, 1));
  gu::set_sbits(sx.create_driver_pin(0), 4);
  sx.create_driver_pin(0).connect_sink(graph->get_output_pin("sx"));
  // A Not is not wiring, so the module is emitted procedurally.
  auto inv = gu::create_typed_node(*graph, Ntype_op::Not);
  graph->get_input_pin("b").connect_sink(gu::setup_sink_pid(inv, 0));
  gu::set_ubits(inv.create_driver_pin(0), 2);
  inv.create_driver_pin(0).connect_sink(graph->get_output_pin("nb"));
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  ASSERT_NE(verilog.find("output reg"), std::string::npos) << verilog;  // procedural, not structural
  EXPECT_NE(verilog.find("input [1:0] a"), std::string::npos) << verilog;
  EXPECT_NE(verilog.find("{a,b}"), std::string::npos) << verilog;
  EXPECT_EQ(verilog.find("'b0,a}"), std::string::npos) << verilog;
  EXPECT_NE(verilog.find("$signed(s[1:0])"), std::string::npos) << verilog;
}

// A constant reset is a LEVEL: `negreset` applies to it as to a signal (pass.cprop folds known
// ones at compile; a graph that skipped compile still has them). A specialized active-low reset
// tied high never fires; tied low it always does.
TEST(CgenVerilog, ConstantResetHonorsNegreset) {
  const std::string name = "constant_reset_negreset";
  auto& lib = livehd::Hhds_graph_library::instance("lgdb_" + name);
  auto io = lib.create_io(name);
  io->add_input("clk", 1);
  io->set_bits("clk", 1);
  io->set_unsign("clk", true);
  io->add_input("d", 2);
  io->set_bits("d", 4);
  io->set_unsign("d", true);
  io->add_output("q_released", 3);
  io->set_bits("q_released", 4);
  io->set_unsign("q_released", true);
  io->add_output("q_asserted", 4);
  io->set_bits("q_asserted", 4);
  io->set_unsign("q_asserted", true);
  auto graph = io->create_graph();
  gu::set_ubits(graph->get_input_pin("clk"), 1);
  gu::set_ubits(graph->get_input_pin("d"), 4);
  for (const auto& [output, level] : {
           std::pair{"q_released", 1},
           std::pair{"q_asserted", 0}
  }) {
    auto flop = gu::create_typed_node(*graph, Ntype_op::Flop);
    graph->get_input_pin("clk").connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
    graph->get_input_pin("d").connect_sink(gu::setup_sink_by_name(flop, "din"));
    gu::create_const(*graph, *Dlop::create_integer(level)).connect_sink(gu::setup_sink_by_name(flop, "reset_pin"));
    gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(flop, "negreset"));
    gu::create_const(*graph, *Dlop::create_integer(5)).connect_sink(gu::setup_sink_by_name(flop, "initial"));
    gu::set_ubits(flop.create_driver_pin(0), 4);
    flop.create_driver_pin(0).connect_sink(graph->get_output_pin(output));
  }
  std::filesystem::create_directories(name);
  Cgen_verilog{name}.do_from_graph(graph);
  std::ifstream input(name + "/" + name + ".v");
  const std::string verilog{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  // Exactly one reset test (the asserted flop's), spelled as the always-true level.
  size_t tests = 0;
  for (auto pos = verilog.find("if ("); pos != std::string::npos; pos = verilog.find("if (", pos + 1)) {
    ++tests;
  }
  EXPECT_EQ(tests, 1U) << verilog;
  EXPECT_NE(verilog.find("if (1'b1)"), std::string::npos) << verilog;
  EXPECT_EQ(verilog.find("if (!"), std::string::npos) << verilog;
}

}  // namespace
