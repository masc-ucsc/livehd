// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "specialize.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "fold_engine.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "random_graphs_test.hpp"

namespace {
namespace gu = livehd::graph_util;

// Per-bit facts cross an instance boundary in the shared mode: two instances drive input `a` with bit 0 set (one of
// them with bit 1 set as well), so the copy they share reads bit 0 as 1; its output `a & 1` is then the constant 1,
// which each instance's readers in the parent read. A partly constant input makes no copy in the per-binding mode.
struct Bits_design {
  hhds::GraphLibrary library;
  std::shared_ptr<hhds::Graph> child, parent;
  hhds::Node_class first, second, reader;
  std::vector<std::shared_ptr<hhds::Graph>> graphs;
  explicit Bits_design(bool stateful) {
    auto child_io = library.create_io("child");
    child_io->add_input("a", 1);
    child_io->add_input("clock", 2);
    child_io->add_output("y", 3);
    for (const auto name : {"a", "y"}) {
      child_io->set_bits(name, 8);
      child_io->set_unsign(name, true);
    }
    child_io->set_bits("clock", 1);
    child_io->set_unsign("clock", true);
    child = child_io->create_graph();
    gu::set_ubits(child->get_input_pin("a"), 8);
    auto low = gu::create_typed_node(*child, Ntype_op::And);
    child->get_input_pin("a").connect_sink(gu::setup_sink_by_name(low, "as"));
    gu::create_const(*child, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(low, "as"));
    auto value = low.create_driver_pin(0);
    gu::set_ubits(value, 8);
    if (stateful) {
      auto flop = gu::create_typed_node(*child, Ntype_op::Flop);
      value.connect_sink(gu::setup_sink_by_name(flop, "din"));
      child->get_input_pin("clock").connect_sink(gu::setup_sink_by_name(flop, "clock_pin"));
      auto q = flop.create_driver_pin(0);
      gu::set_ubits(q, 8);
      auto mix = gu::create_typed_node(*child, Ntype_op::Xor);  // y = q ^ (a & 1): the comb part is what folds
      q.connect_sink(gu::setup_sink_by_name(mix, "as"));
      value.connect_sink(gu::setup_sink_by_name(mix, "as"));
      value = mix.create_driver_pin(0);
      gu::set_ubits(value, 8);
    }
    value.connect_sink(child->get_output_pin("y"));

    auto parent_io = library.create_io("parent");
    parent_io->add_input("x", 1);
    parent_io->add_input("clock", 2);
    parent_io->add_output("o", 3);
    for (const auto name : {"x", "o"}) {
      parent_io->set_bits(name, 8);
      parent_io->set_unsign(name, true);
    }
    parent_io->set_bits("clock", 1);
    parent_io->set_unsign("clock", true);
    parent = parent_io->create_graph();
    gu::set_ubits(parent->get_input_pin("x"), 8);
    const auto instance = [&](int tied) {
      auto drive = gu::create_typed_node(*parent, Ntype_op::Or);
      parent->get_input_pin("x").connect_sink(gu::setup_sink_by_name(drive, "as"));
      gu::create_const(*parent, *Dlop::create_integer(tied)).connect_sink(gu::setup_sink_by_name(drive, "as"));
      gu::set_ubits(drive.create_driver_pin(0), 8);
      auto call = gu::create_typed_node(*parent, Ntype_op::Sub);
      call.set_subnode(child_io);
      drive.create_driver_pin(0).connect_sink(call.create_sink_pin(1));
      parent->get_input_pin("clock").connect_sink(call.create_sink_pin(2));
      gu::set_ubits(call.create_driver_pin(3), 8);
      return call;
    };
    first = instance(1);
    second = instance(3);
    reader = gu::create_typed_node(*parent, Ntype_op::Sum);
    first.create_driver_pin(3).connect_sink(gu::setup_sink_by_name(reader, "as"));
    second.create_driver_pin(3).connect_sink(gu::setup_sink_by_name(reader, "as"));
    gu::set_ubits(reader.create_driver_pin(0), 8);
    reader.create_driver_pin(0).connect_sink(parent->get_output_pin("o"));
    graphs = {child, parent};
  }
  [[nodiscard]] static size_t count(hhds::Graph& g, Ntype_op op) {
    size_t n = 0;
    for (auto node : g.body().nodes()) {
      n += gu::type_op_of(node) == op ? 1 : 0;
    }
    return n;
  }
};

// One stateful body, two callers. Both feed back (y < k ? y[hi-1:0] : k).
// A two-bit slice is exact for k=4 because the mux takes it only for y<4.
TEST(SpecializeBits, LocalizeLosslessFeedbackPerBinding) {
  for (const auto& [other_k, hi, use_mux, copies_expected] : {
           std::tuple{4, 2, false, 1},
           {3, 2, false, 2},
           {4, 1, false, 0},
           {4, 2,  true, 1}
  }) {
    Bits_design d(/*stateful=*/true);
    auto& child = *d.child;
    auto& parent = *d.parent;
    const auto a = child.get_input_pin("a");
    const auto y = child.get_output_pin("y");
    auto old = y.get_driver_pin();
    y.del_sink(old);
    // Return the registered value, and consume the feedback in a guarded update.
    hhds::Node_class flop;
    for (auto n : child.body().nodes()) {
      if (gu::type_op_of(n) == Ntype_op::Flop) {
        flop = n;
      }
    }
    const auto q = flop.get_driver_pin(0);
    q.connect_sink(y);
    auto mask = gu::create_typed_node(child, use_mux ? Ntype_op::Mux : Ntype_op::And);
    if (use_mux) {
      auto enable = gu::create_get_mask(child, q, 0, 1).create_driver_pin(0);
      gu::set_ubits(enable, 1);
      enable.connect_sink(gu::setup_sink_pid(mask, 0));
      gu::create_const(child, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_pid(mask, 1));
      a.connect_sink(gu::setup_sink_pid(mask, 2));
    } else {
      a.connect_sink(gu::setup_sink_by_name(mask, "as"));
      q.connect_sink(gu::setup_sink_by_name(mask, "as"));
    }
    auto gt = gu::create_typed_node(child, Ntype_op::GT);
    mask.create_driver_pin(0).connect_sink(gu::setup_sink_pid(gt, 0));
    q.connect_sink(gu::setup_sink_pid(gt, 1));
    auto din = gu::find_sink_pin(flop, "din");
    din.del_sink(din.get_driver_pin());
    auto mux = gu::create_typed_node(child, Ntype_op::Mux);
    gt.create_driver_pin(0).connect_sink(gu::setup_sink_pid(mux, 0));
    a.connect_sink(gu::setup_sink_pid(mux, 1));
    q.connect_sink(gu::setup_sink_pid(mux, 2));
    mux.create_driver_pin(0).connect_sink(din);

    const auto feedback = [&](hhds::Node_class call, int k) {
      const auto x = call.get_driver_pin(3);
      const auto limit = gu::create_const(parent, *Dlop::create_integer(k));
      auto lt = gu::create_typed_node(parent, Ntype_op::LT);
      x.connect_sink(gu::setup_sink_pid(lt, 0));
      limit.connect_sink(gu::setup_sink_pid(lt, 1));
      auto pick = gu::create_typed_node(parent, Ntype_op::Mux);
      lt.create_driver_pin(0).connect_sink(gu::setup_sink_pid(pick, 0));
      limit.connect_sink(gu::setup_sink_pid(pick, 1));
      gu::create_get_mask(parent, x, 0, hi).create_driver_pin(0).connect_sink(gu::setup_sink_pid(pick, 2));
      auto sink = call.get_sink_pin(1);
      sink.del_sink(sink.get_driver_pin());
      const auto value = pick.create_driver_pin(0);
      gu::set_ubits(value, 3);
      value.connect_sink(sink);
    };
    feedback(d.first, 4);
    feedback(d.second, other_k);
    const int copies = livehd::specialize::specialize_constants(d.graphs, {.max_versions = 64});
    EXPECT_EQ(copies, copies_expected);
    EXPECT_TRUE(a.has_sink());  // the original definition is still valid as an independent top
    const auto first = d.first.get_subnode_graph();
    const auto second = d.second.get_subnode_graph();
    if (hi == 1) {
      EXPECT_EQ(first, d.child);
      EXPECT_EQ(second, d.child);
      continue;
    }
    EXPECT_NE(first, d.child);
    EXPECT_NE(second, d.child);
    EXPECT_EQ(first == second, other_k == 4);
    for (const auto& copy : {first, second}) {
      EXPECT_FALSE(copy->get_input_pin("a").has_sink());
      EXPECT_EQ(d.count(*copy, Ntype_op::GT), 0u);
      EXPECT_EQ(d.count(*copy, Ntype_op::LT), 1u);
      EXPECT_EQ(d.count(*copy, Ntype_op::Flop), 1u);
    }
  }
}

TEST(SpecializeBits, SharedModeCarriesTheBitsEveryInstanceAgreesOn) {
  Bits_design d(/*stateful=*/false);
  EXPECT_EQ(livehd::specialize::specialize_constants(d.graphs, {.max_versions = 1}), 1);
  auto copy = d.first.get_subnode_graph();
  ASSERT_TRUE(copy);
  EXPECT_NE(copy.get(), d.child.get());
  EXPECT_EQ(copy.get(), d.second.get_subnode_graph().get());
  // inside the copy `a & 1` folded to the constant 1 ...
  const auto y = copy->get_output_pin("y").get_driver_pin();
  ASSERT_TRUE(y.is_const());
  EXPECT_TRUE(gu::const_of(y).is_known_eq(*Dlop::create_integer(1)));
  // ... and the parent folded 1 + 1
  const auto o = d.parent->get_output_pin("o").get_driver_pin();
  ASSERT_TRUE(o.is_const());
  EXPECT_TRUE(gu::const_of(o).is_known_eq(*Dlop::create_integer(2)));
  // the original definition is untouched
  EXPECT_EQ(Bits_design::count(*d.child, Ntype_op::And), 1u);
}

TEST(SpecializeBits, PerBindingModeKeepsTheDefinitionOfAPartlyConstantInput) {
  Bits_design d(/*stateful=*/false);
  EXPECT_EQ(livehd::specialize::specialize_constants(d.graphs, {.max_versions = 64}), 0);
  EXPECT_EQ(d.first.get_subnode_graph().get(), d.child.get());
  EXPECT_EQ(d.graphs.size(), 2u);
}

// A callee whose `__valid` activation an instance ties to 1 starts a token every cycle. The valid chain
// tolg built for the activation (a 1-bit flop delaying `__valid`, reset to "no token") is 1 from the first cycle, as
// in a callee with no activation port, so in the copy the chain flop folds away with the payload enable it drove.
TEST(SpecializeConstants, AnActivationTiedToOneDropsItsValidChain) {
  for (const int max_versions : {1, 64}) {
    SCOPED_TRACE(max_versions);
    hhds::GraphLibrary library;
    auto child_io = library.create_io("child");
    child_io->add_input("a", 1);
    child_io->add_input("__valid", 2);
    child_io->add_input("clock", 3);
    child_io->add_output("y", 4);
    child_io->set_bits("a", 8);
    child_io->set_bits("y", 8);
    child_io->set_bits("__valid", 1);
    child_io->set_bits("clock", 1);
    for (const auto name : {"a", "__valid", "clock", "y"}) {
      child_io->set_unsign(name, true);
    }
    auto child = child_io->create_graph();
    gu::set_ubits(child->get_input_pin("a"), 8);
    auto chain = gu::create_typed_node(*child, Ntype_op::Flop);  // valid_v1 = __valid one cycle later
    child->get_input_pin("__valid").connect_sink(gu::setup_sink_by_name(chain, "din"));
    child->get_input_pin("clock").connect_sink(gu::setup_sink_by_name(chain, "clock_pin"));
    gu::set_ubits(chain.create_driver_pin(0), 1);
    auto payload = gu::create_typed_node(*child, Ntype_op::Flop);  // the stage-1 payload loads under valid_v1
    child->get_input_pin("a").connect_sink(gu::setup_sink_by_name(payload, "din"));
    child->get_input_pin("clock").connect_sink(gu::setup_sink_by_name(payload, "clock_pin"));
    chain.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(payload, "enable"));
    gu::set_ubits(payload.create_driver_pin(0), 8);
    payload.create_driver_pin(0).connect_sink(child->get_output_pin("y"));

    auto parent_io = library.create_io("parent");
    parent_io->add_input("a", 1);
    parent_io->add_input("clock", 2);
    parent_io->add_output("y", 3);
    parent_io->set_bits("a", 8);
    parent_io->set_bits("y", 8);
    parent_io->set_bits("clock", 1);
    for (const auto name : {"a", "clock", "y"}) {
      parent_io->set_unsign(name, true);
    }
    auto parent = parent_io->create_graph();
    auto call = gu::create_typed_node(*parent, Ntype_op::Sub);
    call.set_subnode(child_io);
    parent->get_input_pin("a").connect_sink(call.create_sink_pin(1));
    gu::create_const(*parent, *Dlop::create_integer(1)).connect_sink(call.create_sink_pin(2));
    parent->get_input_pin("clock").connect_sink(call.create_sink_pin(3));
    call.create_driver_pin(4).connect_sink(parent->get_output_pin("y"));
    std::vector<std::shared_ptr<hhds::Graph>> graphs{child, parent};
    livehd::specialize::specialize_constants(graphs, {.max_versions = max_versions});
    const auto copy = call.get_subnode_graph();
    ASSERT_TRUE(copy);
    ASSERT_NE(copy.get(), child.get());
    size_t flops = 0;
    for (auto node : copy->body().nodes()) {
      if (gu::type_op_of(node) != Ntype_op::Flop) {
        continue;
      }
      ++flops;
      const auto en = gu::get_driver_of_sink_name(node, "enable");
      EXPECT_TRUE(en.is_invalid() || (en.is_const() && gu::const_of(en).is_known_true())) << "the payload loads every cycle";
    }
    EXPECT_EQ(flops, 1u) << "only the payload flop is left";
    EXPECT_EQ(Bits_design::count(*child, Ntype_op::Flop), 2u) << "the original definition keeps its chain";
  }
}

// A one-hot selector, y = (select0 ? a : 0) | (select1 ? b : 0), three times in one parent: `both` is live, `one` never selects
// `b`, `other` never selects `a`, and `again` is tied like `one`. All instances share no constant. A `wrap` around the selector
// of `one` says which level it is at: a copy below a copy has to follow the instances of its own parent.
struct Selectors {
  hhds::GraphLibrary library;
  std::vector<std::shared_ptr<hhds::Graph>> graphs;
  std::shared_ptr<hhds::Graph> selector, wrap, parent;
  hhds::Node_class both, one, other, again;

  static void port(hhds::GraphIO& io, std::string_view name, int pid, int bits, bool input) {
    input ? io.add_input(name, pid) : io.add_output(name, pid);
    io.set_bits(name, bits);
    io.set_unsign(name, true);
  }
  static std::shared_ptr<hhds::GraphIO> interface(hhds::GraphLibrary& library, std::string_view name) {
    auto io = library.create_io(name);
    port(*io, "select", 1, 2, true);
    port(*io, "a", 2, 8, true);
    port(*io, "b", 3, 8, true);
    port(*io, "y", 4, 8, false);
    return io;
  }
  Selectors() {
    const auto body = [](hhds::GraphIO& io) {
      auto graph = io.create_graph();
      for (const auto& input : io.get_input_pin_decls()) {
        gu::set_ubits(graph->get_input_pin(input.name), static_cast<int>(input.bits));
      }
      return graph;
    };
    selector = body(*interface(library, "selector"));
    auto& g = *selector;
    auto any = gu::create_typed_node(g, Ntype_op::Or);
    for (int k = 0; k < 2; ++k) {
      auto bit = gu::create_get_mask(g, g.get_input_pin("select"), k);
      gu::set_ubits(bit.create_driver_pin(0), 1);
      auto lane = gu::create_typed_node(g, Ntype_op::Mux);
      bit.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(lane, "s"));
      gu::create_const(g, *Dlop::create_integer(0)).connect_sink(lane.create_sink_pin(1));
      g.get_input_pin(k == 0 ? "a" : "b").connect_sink(lane.create_sink_pin(2));
      gu::set_ubits(lane.create_driver_pin(0), 8);
      lane.create_driver_pin(0).connect_sink(gu::setup_sink_by_name(any, "as"));
    }
    gu::set_ubits(any.create_driver_pin(0), 8);
    any.create_driver_pin(0).connect_sink(g.get_output_pin("y"));

    wrap = body(*interface(library, "wrap"));
    auto inside = gu::create_typed_node(*wrap, Ntype_op::Sub);
    inside.set_subnode(selector->get_io());
    for (int k = 0; k < 3; ++k) {
      wrap->get_input_pin(std::array{"select", "a", "b"}[k]).connect_sink(inside.create_sink_pin(k + 1));
    }
    gu::set_ubits(inside.create_driver_pin(4), 8);
    inside.create_driver_pin(4).connect_sink(wrap->get_output_pin("y"));

    auto io = library.create_io("parent");
    port(*io, "s", 1, 2, true);
    port(*io, "t", 2, 1, true);
    port(*io, "a", 3, 8, true);
    port(*io, "b", 4, 8, true);
    for (int k = 0; k < 4; ++k) {
      port(*io, std::array{"both", "one", "other", "again"}[k], 5 + k, 8, false);
    }
    parent = body(*io);
    const auto make = [&](std::string_view output, const hhds::Pin_class& select) {
      auto call = gu::create_typed_node(*parent, Ntype_op::Sub);
      call.set_subnode(wrap->get_io());
      select.connect_sink(call.create_sink_pin(1));
      parent->get_input_pin("a").connect_sink(call.create_sink_pin(2));
      parent->get_input_pin("b").connect_sink(call.create_sink_pin(3));
      gu::set_ubits(call.create_driver_pin(4), 8);
      call.create_driver_pin(4).connect_sink(parent->get_output_pin(output));
      return call;
    };
    auto upper = gu::create_typed_node(*parent, Ntype_op::SHL);
    parent->get_input_pin("t").connect_sink(gu::setup_sink_by_name(upper, "a"));
    gu::create_const(*parent, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_by_name(upper, "b"));
    gu::set_ubits(upper.create_driver_pin(0), 2);
    both = make("both", parent->get_input_pin("s"));
    one = make("one", parent->get_input_pin("t"));
    other = make("other", upper.create_driver_pin(0));
    again = make("again", parent->get_input_pin("t"));
    graphs = {selector, wrap, parent};
  }
  // The selector below one of the parent's instances.
  static std::shared_ptr<hhds::Graph> below(const hhds::Node_class& call) {
    for (auto node : call.get_subnode_graph()->body().nodes()) {
      if (gu::is_type_sub(node)) {
        return node.get_subnode_graph();
      }
    }
    return nullptr;
  }
  static bool reads(const std::shared_ptr<hhds::Graph>& g, std::string_view port) {
    const auto pin = g->get_input_pin(port);
    return pin.out_edges().begin() != pin.out_edges().end();
  }
};

TEST(SpecializeBits, InstancesWithOtherConstantsGetTheirOwnCopy) {
  {
    Selectors d;  // one context for all: nothing is known of any input
    livehd::specialize::specialize_constants(d.graphs, {.state_free_only = true});
    EXPECT_EQ(d.one.get_subnode_graph().get(), d.both.get_subnode_graph().get());
    EXPECT_TRUE(Selectors::reads(Selectors::below(d.one), "b"));
  }
  Selectors d;
  livehd::specialize::specialize_constants(d.graphs, {.state_free_only = true, .max_splits = 16});
  EXPECT_EQ(d.both.get_subnode_graph().get(), d.wrap.get());
  EXPECT_EQ(d.one.get_subnode_graph().get(), d.again.get_subnode_graph().get()) << "the same ties share a copy";
  EXPECT_NE(d.one.get_subnode_graph().get(), d.other.get_subnode_graph().get());
  const std::tuple<hhds::Node_class, bool, bool> expected[] = {
      { d.both,  true,  true},
      {  d.one,  true, false},
      {d.other, false,  true}
  };
  for (const auto& [call, a, b] : expected) {
    const auto body = Selectors::below(call);
    ASSERT_TRUE(body);
    EXPECT_EQ(Selectors::reads(body, "a"), a) << body->get_name();
    EXPECT_EQ(Selectors::reads(body, "b"), b) << body->get_name();
  }
}

// The copies cost synthesis time, so their number has a limit; the instances that get none share one context as before.
TEST(SpecializeBits, TheNumberOfCopiesIsLimited) {
  Selectors d;
  livehd::specialize::specialize_constants(d.graphs, {.state_free_only = true, .max_splits = 1});
  EXPECT_NE(d.one.get_subnode_graph().get(), d.both.get_subnode_graph().get());
  EXPECT_EQ(d.one.get_subnode_graph().get(), d.again.get_subnode_graph().get());
  EXPECT_FALSE(Selectors::reads(Selectors::below(d.one), "b"));
  EXPECT_EQ(d.other.get_subnode_graph().get(), d.both.get_subnode_graph().get());
  EXPECT_TRUE(Selectors::reads(Selectors::below(d.both), "a") && Selectors::reads(Selectors::below(d.both), "b"));
}

// Whatever is copied, tied and folded, the outputs keep their value for every input: random definitions three levels deep, their
// instances tied to random constants.
TEST(SpecializeBits, RandomHierarchiesKeepTheirValue) {
  size_t copies = 0;
  for (unsigned round = 0; round < 150; ++round) {
    for (const int splits : {0, 1, 16}) {
      std::mt19937 random(round);
      hhds::GraphLibrary library;
      livehd::random_graphs::Maker make(random, library, /*cuts=*/false, /*instance_percent=*/45);
      const auto leaf = make.definition("leaf",
                                        {
                                            {2,           true},
                                            {3, round % 2 == 0}
      },
                                        2, 5, {});
      const auto middle = make.definition("middle",
                                          {
                                              {2, true},
                                              {2, true}
      },
                                          2, 5, {leaf});
      const auto top = make.definition("top",
                                       {
                                           {2, true},
                                           {2, true},
                                           {3, true}
      },
                                       3, 7, {leaf, middle});
      const auto outputs = [&] {
        std::vector<int64_t> all;
        for (int64_t v = 0; v < 128; ++v) {
          livehd::random_graphs::Values values({
              {1,        v & 3},
              {2, (v >> 2) & 3},
              {3,       v >> 4}
          });
          for (const auto& port : top->get_io()->get_output_pin_decls()) {
            all.push_back(livehd::random_graphs::cut(values.of(top->get_output_pin(port.name).get_driver_pin()), static_cast<int>(port.bits), port.unsign));
          }
        }
        return all;
      };
      const auto before = outputs();
      std::vector<std::shared_ptr<hhds::Graph>> graphs{leaf, middle, top};
      copies += static_cast<size_t>(livehd::specialize::specialize_constants(graphs, {.state_free_only = true, .max_splits = splits}));
      ASSERT_EQ(outputs(), before) << "round " << round << " splits " << splits;
    }
  }
  EXPECT_GT(copies, 150U);
}

TEST(SpecializeBits, AStatefulDefinitionIsSkippedOrRefinedInPlace) {
  {
    Bits_design d(/*stateful=*/true);
    EXPECT_EQ(livehd::specialize::specialize_constants(d.graphs, {.state_free_only = true}), 0);
    EXPECT_EQ(d.first.get_subnode_graph().get(), d.child.get());
    EXPECT_EQ(Bits_design::count(*d.child, Ntype_op::Xor), 1u);
  }
  Bits_design d(/*stateful=*/true);
  EXPECT_EQ(livehd::specialize::specialize_constants(d.graphs, {.state_free_only = true, .stateful_in_place = true}), 0);
  EXPECT_EQ(d.first.get_subnode_graph().get(), d.child.get());  // same definition, same name
  EXPECT_EQ(d.graphs.size(), 2u);
  // y = q ^ 1 now: the `a & 1` under the Xor is the constant 1, and the register reads a constant
  EXPECT_EQ(Bits_design::count(*d.child, Ntype_op::Flop), 1u);
  bool reads_one = false;
  for (auto node : d.child->body().nodes()) {
    if (gu::type_op_of(node) != Ntype_op::Flop) {
      continue;
    }
    const auto din = gu::get_driver_of_sink_name(node, "din");
    reads_one = din.is_const() && gu::const_of(din).is_known_eq(*Dlop::create_integer(1));
  }
  EXPECT_TRUE(reads_one);
}

}  // namespace

// refold_private_body is the fold site cgen_sim (post-splice, sim cost), the synthesis state sweep (synth cost)
// and specialize_constants share: it folds with the e-graph engine and counts under its site.
TEST(SpecializeRefold, FoldsAndCountsUnderItsSite) {
  livehd::fold_counters_reset();
  hhds::GraphLibrary lib;
  auto io = lib.create_io("refold_site");
  io->add_output("o0", 0);
  io->set_bits("o0", 8);
  io->set_unsign("o0", true);
  auto g = io->create_graph();
  auto sum = gu::create_typed_node(*g, Ntype_op::Sum);
  gu::create_const(*g, *Dlop::create_integer(20)).connect_sink(gu::setup_sink_by_name(sum, "as"));
  gu::create_const(*g, *Dlop::create_integer(22)).connect_sink(gu::setup_sink_by_name(sum, "as"));
  sum.create_driver_pin(0).connect_sink(g->get_output_pin("o0"));
  livehd::specialize::refold_private_body(g, livehd::specialize::Refold_cost::sim, "test.refold");
  EXPECT_GE(livehd::fold_count("test.refold"), 1u);
  for (auto node : g->body().nodes()) {
    EXPECT_NE(gu::type_op_of(node), Ntype_op::Sum) << "the constant sum folds";
  }
}

// An incremental caller can be re-lowered while its old specialized callee remains in the library.
// Reusing the same constant binding must refresh that one definition, not create a second IO with its name.
TEST(SpecializeConstants, RebuiltCallerRefreshesAnExistingVersion) {
  for (const int max_versions : {1, 64}) {
    SCOPED_TRACE(max_versions);
    hhds::GraphLibrary library;
    auto child_io = library.create_io("child");
    child_io->add_input("a", 1);
    child_io->add_input("cfg", 2);
    child_io->add_output("y", 3);
    for (const auto name : {"a", "cfg", "y"}) {
      child_io->set_bits(name, 8);
      child_io->set_unsign(name, true);
    }
    auto child = child_io->create_graph();
    auto sum = gu::create_typed_node(*child, Ntype_op::Sum);
    child->get_input_pin("a").connect_sink(gu::setup_sink_by_name(sum, "as"));
    child->get_input_pin("cfg").connect_sink(gu::setup_sink_by_name(sum, "as"));
    gu::set_ubits(sum.create_driver_pin(0), 8);
    sum.create_driver_pin(0).connect_sink(child->get_output_pin("y"));

    auto parent_io = library.create_io("parent");
    parent_io->add_input("a", 1);
    parent_io->add_output("y", 2);
    for (const auto name : {"a", "y"}) {
      parent_io->set_bits(name, 8);
      parent_io->set_unsign(name, true);
    }
    auto parent = parent_io->create_graph();
    auto call = gu::create_typed_node(*parent, Ntype_op::Sub);
    call.set_subnode(child_io);
    parent->get_input_pin("a").connect_sink(call.create_sink_pin(1));
    gu::create_const(*parent, *Dlop::create_integer(7)).connect_sink(call.create_sink_pin(2));
    call.create_driver_pin(3).connect_sink(parent->get_output_pin("y"));
    std::vector<std::shared_ptr<hhds::Graph>> graphs{child, parent};
    livehd::specialize::specialize_constants(graphs, {.max_versions = max_versions});
    auto first = call.get_subnode_graph();
    ASSERT_TRUE(first);
    ASSERT_NE(first.get(), child.get());
    const auto gid = first->get_gid();
    const std::string name{first->get_name()};

    call.set_subnode(child_io);
    sum.del_node();
    auto changed = gu::create_typed_node(*child, Ntype_op::Xor);
    child->get_input_pin("a").connect_sink(gu::setup_sink_by_name(changed, "as"));
    child->get_input_pin("cfg").connect_sink(gu::setup_sink_by_name(changed, "as"));
    gu::set_ubits(changed.create_driver_pin(0), 8);
    changed.create_driver_pin(0).connect_sink(child->get_output_pin("y"));
    livehd::specialize::specialize_constants(graphs, {.max_versions = max_versions});
    const auto second = call.get_subnode_graph();
    ASSERT_TRUE(second);
    EXPECT_EQ(second->get_gid(), gid);
    EXPECT_EQ(second->get_name(), name);
    ASSERT_TRUE(library.find_io(name));
    EXPECT_EQ(library.find_io(name)->get_graph().get(), second.get());
    EXPECT_EQ(library.all_io_gids().size(), 3u);
    size_t xors = 0;
    for (auto node : second->body().nodes()) {
      xors += gu::type_op_of(node) == Ntype_op::Xor;
      EXPECT_NE(gu::type_op_of(node), Ntype_op::Sum);
    }
    EXPECT_GT(xors, 0u) << "an existing version must be rebuilt from the changed callee";
  }
}
