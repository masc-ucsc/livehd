// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "bitwidth.hpp"
#include "cprop.hpp"
#include "pass_aegraph.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "query.hpp"

namespace {
namespace gu = livehd::graph_util;

TEST(CpropOpSharingProof, SignedEqualityComparesIntegerValues) {
  for (int bits : {1, 4}) {
    for (bool outside : {false, true}) {
      SCOPED_TRACE("bits=" + std::to_string(bits) + " outside=" + std::to_string(outside));
      hhds::GraphLibrary reference_library, implementation_library;
      const auto         build = [&](hhds::GraphLibrary& library, bool constant_result) {
        auto io = library.create_io("signed_eq");
        io->add_input("a", 1);
        io->set_bits("a", bits);
        io->set_unsign("a", false);
        io->add_output("out", 2);
        io->set_bits("out", 1);
        io->set_unsign("out", true);
        auto graph = io->create_graph();
        gu::set_sbits(graph->get_input_pin("a"), bits);
        auto output = gu::create_const(*graph, *Dlop::create_integer(0));
        if (!constant_result) {
          auto eq = gu::create_typed_node(*graph, Ntype_op::EQ);
          gu::setup_sink_pid(eq, 0).connect_driver(graph->get_input_pin("a"));
          const int value = (1 << (outside ? bits : bits - 1)) - 1;
          gu::setup_sink_pid(eq, 0).connect_driver(gu::create_const(*graph, *Dlop::create_integer(value)));
          output = eq.create_driver_pin(0);
          gu::set_ubits(output, 1);
        }
        output.connect_sink(graph->get_output_pin("out"));
        return graph;
      };
      auto                     reference      = build(reference_library, false);
      auto                     implementation = build(implementation_library, true);
      livehd::lec::Lec_options options;
      options.cones   = "false";
      options.work_budget = 5;
      auto result     = livehd::lec::prove_equal(reference.get(), implementation.get(), options);
      EXPECT_EQ(result.verdict, outside ? livehd::lec::Verdict::Proven : livehd::lec::Verdict::Refuted) << result.detail;
    }
  }
}

TEST(CpropOpSharingProof, MixedSignsAndNarrowObservation) {
  for (auto op : {Ntype_op::Sum,
                  Ntype_op::Mult,
                  Ntype_op::LT,
                  Ntype_op::GT,
                  Ntype_op::EQ,
                  Ntype_op::SRA,
                  Ntype_op::Div,
                  Ntype_op::Rem,
                  Ntype_op::Sext,
                  Ntype_op::Rxor,
                  Ntype_op::Popcount,
                  Ntype_op::Get_mask}) {
    for (int output_bits : {3, 12}) {
      SCOPED_TRACE(std::string{Ntype::get_name(op)} + " output=" + std::to_string(output_bits));
      hhds::GraphLibrary reference_library, implementation_library;
      auto               io = reference_library.create_io("opshare");
      io->add_input("s", 1);
      io->set_bits("s", 8);
      io->set_unsign("s", false);
      io->add_input("a", 2);
      io->set_bits("a", 4);
      io->set_unsign("a", false);
      io->add_input("b", 3);
      io->set_bits("b", 6);
      io->set_unsign("b", true);
      io->add_output("out", 4);
      io->set_bits("out", output_bits);
      io->set_unsign("out", true);
      auto ref = io->create_graph();
      // Match the reader's complete IO contract: the finite encoders consume
      // pin sign hints while bitwidth seeds from the GraphIO declaration.
      gu::set_sbits(ref->get_input_pin("s"), 8);
      gu::set_sbits(ref->get_input_pin("a"), 4);
      gu::set_ubits(ref->get_input_pin("b"), 6);
      const auto constant   = [&](int value) { return gu::create_const(*ref, *Dlop::create_integer(value)); };
      const auto expression = [&](const char* name) {
        auto n = gu::create_typed_node(*ref, op);
        if (op == Ntype_op::Rem) {
          // Remainder has no range-inference rule yet. With divisor 3 its
          // result is in [-2,2], including the signed source's remainder.
          gu::set_sbits(n.create_driver_pin(0), 3);
        }
        if (op == Ntype_op::Get_mask) {
          gu::connect_mask_operands(n,
                                    ref->get_input_pin(name),
                                    livehd::graph_util::mask_window(livehd::graph_util::const_of(constant(7))).first,
                                    livehd::graph_util::mask_window(livehd::graph_util::const_of(constant(7))).second);
        } else {
          gu::setup_sink_pid(n, 0).connect_driver(ref->get_input_pin(name));
          gu::setup_sink_pid(n, Ntype::sink_bank_count(op) == 1 || op == Ntype_op::Sum ? 0 : 1)
              .connect_driver(constant(op == Ntype_op::EQ ? 15 : 3));
        }
        return n.create_driver_pin(0);
      };
      auto mux = gu::create_typed_node(*ref, Ntype_op::Mux);
      mux.create_sink_pin(0).connect_driver(ref->get_input_pin("s"));
      mux.create_sink_pin(1).connect_driver(expression("a"));
      mux.create_sink_pin(2).connect_driver(expression("b"));
      mux.create_driver_pin(0).connect_sink(ref->get_output_pin("out"));
      Bitwidth{10}.do_trans(ref);
      ASSERT_TRUE(implementation_library.copy_from(reference_library, "opshare"));
      auto impl = implementation_library.find_io("opshare")->get_graph();
      livehd::aegraph::fold_with(impl);
      Bitwidth{10}.do_trans(impl);
      size_t operators = 0;
      for (auto n : impl->body().nodes()) {
        operators += gu::type_op_of(n) == op;
      }
      EXPECT_EQ(operators, 1);
      livehd::lec::Lec_options options;
      options.cones     = "false";
      options.work_budget   = 5;
      const auto result = livehd::lec::prove_equal(ref.get(), impl.get(), options);
      EXPECT_EQ(result.verdict, livehd::lec::Verdict::Proven) << result.detail << '\n' << result.witness;
    }
  }
}

TEST(CpropMuxTreeProof, TwoGroupSelectionAndExclusiveDefaults) {
  for (bool hotmux : {false, true}) {
    for (bool default_is_b : {false, true}) {
      hhds::GraphLibrary reference_library, implementation_library;
      auto               io   = reference_library.create_io("select_tree");
      int                port = 0;
      for (auto name : {"s", "c", "d", "e", "f", "a", "b"}) {
        io->add_input(name, ++port);
        io->set_bits(name, 8);
        io->set_unsign(name, false);
      }
      io->add_output("out", ++port);
      io->set_bits("out", 8);
      io->set_unsign("out", false);
      auto ref = io->create_graph();
      for (auto name : {"s", "c", "d", "e", "f", "a", "b"}) {
        gu::set_sbits(ref->get_input_pin(name), 8);
      }
      const auto mux = [&](hhds::Pin_class s, hhds::Pin_class f, hhds::Pin_class t) {
        auto n = gu::create_typed_node(*ref, Ntype_op::Mux);
        n.create_sink_pin(0).connect_driver(s);
        n.create_sink_pin(1).connect_driver(f);
        n.create_sink_pin(2).connect_driver(t);
        return n.create_driver_pin(0);
      };
      auto            a = ref->get_input_pin("a"), b = ref->get_input_pin("b");
      auto            left  = mux(ref->get_input_pin("c"), a, b);
      auto            right = mux(ref->get_input_pin("d"), a, b);
      hhds::Pin_class output;
      if (hotmux) {
        auto n = gu::create_typed_node(*ref, Ntype_op::Hotmux);
        for (int i : {0, 1}) {
          auto eq = gu::create_typed_node(*ref, Ntype_op::EQ);
          gu::setup_sink_pid(eq, 0).connect_driver(ref->get_input_pin("s"));
          gu::setup_sink_pid(eq, 0).connect_driver(gu::create_const(*ref, *Dlop::create_integer(i)));
          n.create_sink_pin(2 * i).connect_driver(eq.create_driver_pin(0));
          n.create_sink_pin(2 * i + 1).connect_driver(i ? right : left);
        }
        n.create_sink_pin(4).connect_driver(default_is_b ? b : a);
        output = n.create_driver_pin(0);
      } else {
        output = mux(ref->get_input_pin("s"), left, right);
        if (default_is_b) {
          // Opposite pair order needs a logical inversion. Five old muxes
          // still save one node after charging that inversion explicitly.
          output = mux(ref->get_input_pin("e"), output, mux(ref->get_input_pin("f"), b, a));
        }
      }
      output.connect_sink(ref->get_output_pin("out"));
      Bitwidth{10}.do_trans(ref);
      ASSERT_TRUE(implementation_library.copy_from(reference_library, "select_tree"));
      auto impl = implementation_library.find_io("select_tree")->get_graph();
      livehd::share_mux_regions(*impl, false);
      Bitwidth{10}.do_trans(impl);
      size_t muxes = 0;
      for (auto node : impl->body().nodes()) {
        muxes += gu::type_op_of(node) == Ntype_op::Mux || gu::type_op_of(node) == Ntype_op::Hotmux;
      }
      EXPECT_EQ(muxes, !hotmux && default_is_b ? 3 : 2);
      livehd::lec::Lec_options options;
      options.cones   = "false";
      options.work_budget = 5;
      auto result     = livehd::lec::prove_equal(ref.get(), impl.get(), options);
      EXPECT_EQ(result.verdict, livehd::lec::Verdict::Proven) << result.detail << '\n' << result.witness;
    }
  }
}
}  // namespace

// A narrowing constant slice under each Hotmux arm is wiring: lifting it out
// would make the inner Hotmux as wide as the producers (minion's vector lanes:
// a 32-bit slice of a 4128-bit shift became a 4128-bit Hotmux). Each arm keeps
// its own slice and no Hotmux is wider than the result.
TEST(CpropHotmuxOpSharing, NarrowingSliceIsNotLiftedAboveTheHotmux) {
  hhds::GraphLibrary library;
  auto               io = library.create_io("hotmux_slice");
  io->add_input("s", 1);
  io->set_bits("s", 2);
  io->add_input("a", 2);
  io->set_bits("a", 64);
  io->add_input("b", 3);
  io->set_bits("b", 64);
  io->add_output("out", 4);
  io->set_bits("out", 8);
  auto g = io->create_graph();
  gu::set_ubits(g->get_input_pin("s"), 2);
  gu::set_ubits(g->get_input_pin("a"), 64);
  gu::set_ubits(g->get_input_pin("b"), 64);
  auto hot = gu::create_typed_node(*g, Ntype_op::Hotmux);
  for (int i = 0; i < 2; ++i) {
    auto eq = gu::create_typed_node(*g, Ntype_op::EQ);
    gu::setup_sink_pid(eq, 0).connect_driver(g->get_input_pin("s"));
    gu::setup_sink_pid(eq, 0).connect_driver(gu::create_const(*g, *Dlop::create_integer(i)));
    gu::set_ubits(eq.create_driver_pin(0), 1);
    auto slice = gu::create_get_mask(*g, g->get_input_pin(i ? "b" : "a"), 0, 8);
    gu::set_ubits(slice.create_driver_pin(0), 8);
    hot.create_sink_pin(2 * i).connect_driver(eq.create_driver_pin(0));
    hot.create_sink_pin(2 * i + 1).connect_driver(slice.create_driver_pin(0));
  }
  gu::set_ubits(hot.create_driver_pin(0), 8);
  hot.create_driver_pin(0).connect_sink(g->get_output_pin("out"));
  livehd::aegraph::fold_with(g);
  size_t slices = 0;
  for (auto n : g->body().nodes()) {
    slices += gu::type_op_of(n) == Ntype_op::Get_mask;
    if (gu::type_op_of(n) == Ntype_op::Hotmux || gu::type_op_of(n) == Ntype_op::Mux) {
      EXPECT_LE(gu::bits_of(n.get_driver_pin(0)), 8) << "a mux carries the bits the slices drop";
    }
  }
  EXPECT_EQ(slices, 2u);
}

TEST(CpropHotmuxOpSharingProof, GroupsPreserveExplicitAndImplicitDefaults) {
  for (auto op : {Ntype_op::Sum, Ntype_op::Div, Ntype_op::SRA}) {
    for (int default_kind = 0; default_kind < 3; ++default_kind) {
      SCOPED_TRACE(std::string{Ntype::get_name(op)} + " default=" + std::to_string(default_kind));
      hhds::GraphLibrary reference_library, implementation_library;
      auto               io = reference_library.create_io("hotmux_opshare");
      for (const auto& [name, pid] : {
               std::pair{"s", 1},
               {"a", 2},
               {"b", 3}
      }) {
        io->add_input(name, pid);
        io->set_bits(name, 8);
        io->set_unsign(name, false);
      }
      io->add_output("out", 4);
      io->set_bits("out", 12);
      io->set_unsign("out", false);
      auto ref = io->create_graph();
      for (auto name : {"s", "a", "b"}) {
        gu::set_sbits(ref->get_input_pin(name), 8);
      }
      const auto constant   = [&](int n) { return gu::create_const(*ref, *Dlop::create_integer(n)); };
      const auto expression = [&](const char* input, int operand) {
        auto n = gu::create_typed_node(*ref, op);
        gu::setup_sink_pid(n, 0).connect_driver(ref->get_input_pin(input));
        gu::setup_sink_pid(n, op == Ntype_op::Sum ? 0 : 1).connect_driver(constant(operand));
        gu::set_sbits(n.create_driver_pin(0), 12);
        return n.create_driver_pin(0);
      };
      auto hot = gu::create_typed_node(*ref, Ntype_op::Hotmux);
      for (int i = 0; i < 2; ++i) {
        auto eq = gu::create_typed_node(*ref, Ntype_op::EQ);
        gu::setup_sink_pid(eq, 0).connect_driver(ref->get_input_pin("s"));
        gu::setup_sink_pid(eq, 0).connect_driver(constant(i));
        gu::set_ubits(eq.create_driver_pin(0), 1);
        hot.create_sink_pin(2 * i).connect_driver(eq.create_driver_pin(0));
        hot.create_sink_pin(2 * i + 1).connect_driver(expression(i ? "b" : "a", op == Ntype_op::SRA ? 3 : 3 + i));
      }
      if (default_kind) {
        hot.create_sink_pin(4).connect_driver(default_kind == 1 ? constant(-7) : expression("s", 3));
      }
      gu::set_sbits(hot.create_driver_pin(0), 12);
      hot.create_driver_pin(0).connect_sink(ref->get_output_pin("out"));
      // Keep identical arm realizations for this direct-IR rewrite, and prove
      // the exact stamped pre/post graphs before any range-dependent cleanup.
      ASSERT_TRUE(implementation_library.copy_from(reference_library, "hotmux_opshare"));
      auto impl = implementation_library.find_io("hotmux_opshare")->get_graph();
      livehd::aegraph::fold_with(impl);
      size_t operators = 0;
      for (auto n : impl->body().nodes()) {
        operators += gu::type_op_of(n) == op;
      }
      EXPECT_EQ(operators, 1);
      livehd::lec::Lec_options options;
      options.cones     = "false";
      options.work_budget   = 5;
      const auto result = livehd::lec::prove_equal(ref.get(), impl.get(), options);
      EXPECT_EQ(result.verdict, livehd::lec::Verdict::Proven) << result.detail << '\n' << result.witness;
    }
  }
}
