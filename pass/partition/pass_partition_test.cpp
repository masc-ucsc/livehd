// This file is distributed under the BSD 3-Clause License. See LICENSE for details.

#include "pass_partition.hpp"

#include <cstdlib>
#include <filesystem>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "color_common.hpp"
#include "flatten.hpp"
#include "graph_library_singleton.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"
#include "pass_color.hpp"

TEST(PartitionColoring, FlattenUsesTheTypedAlgorithmField) {
  using namespace livehd::partition;
  hhds::GraphLibrary library;
  const auto io = library.create_io("top");
  const auto graph = io->create_graph();
  const auto single = [&](Flatten_mode mode) { return flatten_is_single_module(graph.get(), mode); };
  EXPECT_TRUE(single(Flatten_mode::on));
  EXPECT_FALSE(single(Flatten_mode::automatic));
  auto info = graph->get_input_node().attr(livehd::attrs::coloring_info);
  info.set(R"({"region_opts":{"1":{"algorithm":"flat"}},"algorithm":"synth"})");
  EXPECT_FALSE(single(Flatten_mode::automatic));
  info.set(R"({ "algorithm" : "flat" })");
  EXPECT_TRUE(single(Flatten_mode::automatic));
  EXPECT_FALSE(single(Flatten_mode::off));
  info.set(livehd::color::build_coloring_info_json(graph.get(), R"(top"with\escapes)", "flat", "{}"));
  EXPECT_TRUE(single(Flatten_mode::automatic));
  info.set("malformed");
  EXPECT_FALSE(single(Flatten_mode::automatic));
}

TEST(PartitionAdmission, RefusalStopsConstructionAndFreshRetryPreservesConnectivity) {
  namespace gu = livehd::graph_util;
  hhds::GraphLibrary input;
  auto io = input.create_io("top");
  io->add_input("a", 1);
  io->add_output("y", 2);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto first = gu::create_typed_node(*graph, Ntype_op::Not, 1);
  auto last = gu::create_typed_node(*graph, Ntype_op::Not, 1);
  gu::set_color(first, 1);
  gu::set_color(last, 2);
  graph->get_input_pin("a").connect_sink(first.create_sink_pin(0));
  first.create_driver_pin(0).connect_sink(last.create_sink_pin(0));
  last.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
  const auto source_gids = input.all_gids();
  using namespace livehd::partition;
  for (const auto* stop :
       {"begin", "resolve-step", "collect-step", "name_ports-step", "forward-signature-step", "forward-signatures-done", "producer-signature-step",
        "producer-signatures-done", "declare_region_io-step", "emit_region_body-step", "commit", "committed", "build_top-step", "complete"}) {
    SCOPED_TRACE(stop);
    hhds::GraphLibrary output;
    bool refused = false;
    const Admission admission = [&](std::string_view stage, uint64_t) {
      EXPECT_FALSE(refused);  // a single false must stop, even if a later call would allow work
      if (stage == stop) {
        refused = true;
        return false;
      }
      return true;
    };
    EXPECT_FALSE(Pass_partition::build_decomposition({graph}, &output, "top", false, {}, Flatten_mode::off, false, {}, 1, {}, {}, admission));
    EXPECT_TRUE(refused);
    EXPECT_EQ(input.all_gids(), source_gids);
    EXPECT_EQ(graph->get_output_pin("y").get_driver_pin(), last.get_driver_pin(0));
    EXPECT_EQ(last.get_sink_pin(0).get_driver_pin(), first.get_driver_pin(0));
  }
  hhds::GraphLibrary retry;
  ASSERT_TRUE(Pass_partition::build_decomposition({graph}, &retry, "top", false));
  auto result = retry.find_io("top")->get_graph();
  ASSERT_TRUE(result);
  EXPECT_FALSE(result->get_output_pin("y").get_driver_pin().is_invalid());
  unsigned nots = 0;
  for (auto gid : retry.all_gids()) {
    auto body = retry.find_io(gid)->get_graph();
    for (auto node : body->body().nodes()) {
      if (gu::type_op_of(node) == Ntype_op::Not) {
        ++nots;
        EXPECT_FALSE(node.get_sink_pin(0).get_driver_pin().is_invalid());
      }
    }
  }
  EXPECT_EQ(nots, 2U);
  hhds::GraphLibrary exceptional;
  EXPECT_THROW(Pass_partition::build_decomposition({graph}, &exceptional, "top", false, {}, Flatten_mode::off, false, {}, 1, {}, {},
                                                   [](std::string_view, uint64_t) -> bool { throw std::runtime_error("caller failure"); }),
               std::runtime_error);
}

TEST(PartitionAdmission, BuilderRefusalStopsBeforeNextRegionForSingleAndBatchHooks) {
  namespace gu = livehd::graph_util;
  using namespace livehd::partition;
  for (bool single_region : {false, true}) {
    for (bool batch : {false, true}) {
      hhds::GraphLibrary input, output;
      auto io = input.create_io("top");
      io->add_input("a", 1);
      io->add_output("y", 2);
      auto graph = io->create_graph();
      auto driver = graph->get_input_pin("a");
      for (int i = 1; i <= 3; ++i) {
        auto node = gu::create_typed_node(*graph, Ntype_op::Not, 1);
        gu::set_color(node, single_region ? 1 : i);
        driver.connect_sink(node.create_sink_pin(0));
        driver = node.create_driver_pin(0);
      }
      driver.connect_sink(graph->get_output_pin("y"));
      unsigned built = 0;
      bool refused = false;
      const Body_builder hook = [&](const Region_body&) { ++built; };
      const Body_batch_builder batch_hook = [&](std::span<const Region_body> regions) { built += regions.size(); };
      const Admission admission = [&](std::string_view stage, uint64_t work) {
        EXPECT_FALSE(refused);
        if (built) {
          EXPECT_EQ(stage, "built");
          EXPECT_EQ(work, 0U);
          refused = true;
          return false;
        }
        return true;
      };
      EXPECT_FALSE(Pass_partition::build_decomposition({graph}, &output, "top", false, batch ? Body_builder{} : hook, Flatten_mode::off, true,
                                                       batch ? batch_hook : Body_batch_builder{}, 1, {}, {}, admission));
      EXPECT_TRUE(refused);
      EXPECT_EQ(built, 1U);
      EXPECT_EQ(graph->get_output_pin("y").get_driver_pin(), driver);
    }
  }
}

TEST(PartitionReuse, SingleVirtualFlatColorRetainsPreBodyButExplicitFlatDoesNot) {
  namespace gu = livehd::graph_util;
  for (bool virtual_flat : {false, true}) {
    hhds::GraphLibrary input, output;
    auto io = input.create_io("top");
    io->add_input("a", 1);
    io->add_output("y", 2);
    for (const auto* name : {"a", "y"}) {
      io->set_bits(name, 1);
      io->set_unsign(name, true);
    }
    auto graph = io->create_graph();
    auto node = gu::create_typed_node(*graph, Ntype_op::Not, 1);
    gu::set_color(node, 1);
    auto pin = node.create_driver_pin(0);
    gu::set_ubits(pin, 1);
    gu::set_ubits(graph->get_input_pin("a"), 1);
    graph->get_input_pin("a").connect_sink(node.create_sink_pin(0));
    pin.connect_sink(graph->get_output_pin("y"));
    graph->get_input_node().attr(livehd::attrs::coloring_info).set(virtual_flat ? R"({"algorithm":"synth","hier_flat":true})" : R"({"algorithm":"flat"})");
    unsigned calls = 0;
    ASSERT_TRUE(Pass_partition::build_decomposition(
        {graph}, &output, "top", false,
        [&](const livehd::partition::Region_body& region) {
          ++calls;
          EXPECT_EQ(region.module_name, "top");
          EXPECT_EQ(region.pre_body != nullptr, virtual_flat);
          EXPECT_EQ(region.pre_lib != nullptr, virtual_flat);
          if (region.pre_body) {
            EXPECT_FALSE(region.pre_body->get_input_pin("a").is_invalid());
            EXPECT_FALSE(region.pre_body->get_output_pin("y").is_invalid());
            size_t nots = 0;
            for (auto candidate : region.pre_body->body().nodes()) {
              nots += gu::type_op_of(candidate) == Ntype_op::Not;
            }
            EXPECT_EQ(nots, 1);
          }
        },
        livehd::partition::Flatten_mode::automatic, true));
    EXPECT_EQ(calls, 1);
  }
}

TEST(PartitionReuse, LoweredMemoryRetainsComparisonBodyWhenFlattenedInternally) {
  namespace gu = livehd::graph_util;
  hhds::GraphLibrary input, output;
  auto io = input.create_io("memory_primitive");
  io->add_input("a", 1);
  io->add_output("y", 2);
  io->set_bits("a", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  auto node = gu::create_typed_node(*graph, Ntype_op::Not, 1);
  gu::set_color(node, 1);
  graph->get_input_pin("a").connect_sink(node.create_sink_pin(0));
  node.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
  graph->get_input_node().attr(livehd::attrs::memory_module).set(1);
  unsigned calls = 0;
  ASSERT_TRUE(Pass_partition::build_decomposition(
      {graph}, &output, "memory_primitive", false,
      [&](const livehd::partition::Region_body& region) {
        ++calls;
        ASSERT_TRUE(region.reuse_eligible);
        ASSERT_NE(region.pre_body, nullptr);
        ASSERT_NE(region.pre_lib, nullptr);
        auto driver = region.pre_body->get_output_pin("y").get_driver_pin();
        ASSERT_FALSE(driver.is_invalid());
        EXPECT_EQ(gu::type_op_of(driver.get_master_node()), Ntype_op::Not);
        EXPECT_EQ(driver.get_master_node().get_sink_pin(0).get_driver_pin(), region.pre_body->get_input_pin("a"));
      },
      livehd::partition::Flatten_mode::on, true));
  EXPECT_EQ(calls, 1U);
}

// A depth cutoff must not turn shared fan-in into an exponential tree walk.
// Two allocations of the same anonymous graph must also name boundaries alike.
TEST(PartitionNames, DeepReconvergentProducerCones) {
  namespace gu = livehd::graph_util;
  std::vector<std::vector<std::string>> runs;
  for (int run = 0; run < 2; ++run) {
    auto& lib = livehd::Hhds_graph_library::instance("partition_deep_src_" + std::to_string(run));
    auto io = lib.create_io("deep");
    io->add_input("a", 1);
    io->set_bits("a", 4);
    io->add_input("b", 2);
    io->set_bits("b", 4);
    io->add_output("y", 3);
    io->set_bits("y", 4);
    auto g = io->create_graph();
    // Perturb node IDs without changing the live graph.
    if (run != 0) {
      for (int i = 0; i < 7; ++i) {
        auto unused = gu::create_typed_node(*g, Ntype_op::Not, 4);
        unused.del_node();
      }
    }
    auto prev = g->get_input_pin("a");
    auto older = g->get_input_pin("b");
    for (int i = 0; i < 650; ++i) {
      auto node = gu::create_typed_node(*g, Ntype_op::Xor, 4);
      gu::set_color(node, i / 20 + 1);
      auto result = node.create_driver_pin(0);
      gu::set_ubits(result, 4);
      // Xor is a SINGLE bank, so its two operands take consecutive pids. Piling
      // both onto pid 0 left a two-driver sink that any singular get_driver_pin()
      // reader silently halves.
      node.create_sink_pin(0).connect_driver(prev);
      node.create_sink_pin(1).connect_driver(older);
      older = prev;
      prev = result;
    }
    prev.connect_sink(g->get_output_pin("y"));
    auto& out = livehd::Hhds_graph_library::instance("partition_deep_dst_" + std::to_string(run));
    std::vector<std::string> names;
    uint64_t signature_work = 0;
    const livehd::partition::Admission admission = [&](std::string_view stage, uint64_t work) {
      if (stage == "forward-signature-step" || stage == "producer-signature-step") {
        signature_work += work;
      }
      return true;
    };
    ASSERT_TRUE(Pass_partition::build_decomposition(
        {g}, &out, "deep", false,
        [&](const livehd::partition::Region_body& body) {
          for (const auto& port : body.inputs) {
            names.push_back(port.name);
          }
          for (const auto& port : body.outputs) {
            names.push_back(port.name);
          }
        },
        livehd::partition::Flatten_mode::off, false, {}, 64, {}, {}, run ? admission : livehd::partition::Admission{}));
    if (run) {
      EXPECT_GT(signature_work, 650U);
    }
    EXPECT_GT(names.size(), 60U);
    runs.push_back(std::move(names));
  }
  EXPECT_EQ(runs[0], runs[1]);
}

// Nested repeated definitions must retain the flat algorithm's four distinct
// regions, including through save/load and a subsequent recoloring/clear.
// What the last run knows about a region is found by its name. One register gives it, so most edits of the others keep it.
TEST(PartitionNames, ARegionKeepsItsNameThroughAnEdit) {
  namespace gu = livehd::graph_util;
  using Registers = std::vector<std::string>;
  // The names of two regions with these registers.
  const auto names_of = [](const Registers& first, const Registers& second) {
    hhds::GraphLibrary input, output;
    auto io = input.create_io("names");
    hhds::Port_id port = 1;
    io->add_input("d", port++);
    for (const auto* registers : {&first, &second}) {
      for (const auto& name : *registers) {
        io->add_output("out_" + name, port++);
      }
    }
    for (const auto& decl : io->get_output_pin_decls()) {
      io->set_bits(decl.name, 4);
    }
    io->set_bits("d", 4);
    auto graph = io->create_graph();
    int color = 0;
    for (const auto* registers : {&first, &second}) {
      ++color;
      auto from = graph->get_input_pin("d");
      for (const auto& name : *registers) {
        auto logic = gu::create_typed_node(*graph, Ntype_op::Not, 4);
        from.connect_sink(logic.create_sink_pin(0));
        auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, 4);
        flop.attr(hhds::attrs::name).set(name);
        logic.create_driver_pin(0).connect_sink(flop.create_sink_pin(3));
        gu::set_color(logic, color);
        gu::set_color(flop, color);
        from = flop.create_driver_pin(0);
        gu::set_ubits(from, 4);
        from.connect_sink(graph->get_output_pin("out_" + name));
      }
    }
    std::map<int, std::string> names;
    EXPECT_TRUE(Pass_partition::build_decomposition(
        {graph}, &output, "names", false, [&](const livehd::partition::Region_body& region) { names[region.color] = region.body->get_name(); },
        livehd::partition::Flatten_mode::off, true));
    return std::pair{names[1], names[2]};
  };
  const Registers registers{"count", "head", "tail", "valid"}, others{"state", "data"};
  const auto [name, other] = names_of(registers, others);
  EXPECT_NE(name, other);
  unsigned renamed = 0;
  for (size_t i = 0; i < registers.size(); ++i) {
    auto fewer = registers;
    fewer.erase(fewer.begin() + static_cast<ptrdiff_t>(i));
    const auto now = names_of(fewer, others);
    renamed += now.first != name;
    EXPECT_EQ(now.second, other);
  }
  EXPECT_EQ(renamed, 1U) << "only the register that gave the name";
  renamed = 0;
  for (int i = 0; i < 20; ++i) {
    auto more = registers;
    more.push_back("added" + std::to_string(i));
    renamed += names_of(more, others).first != name;
  }
  EXPECT_LT(renamed, 10U);
}

TEST(PartitionNames, AnEditOfOneAdderKeepsTheNamesOfItsLookalikes) {
  namespace gu = livehd::graph_util;
  // Colors that add a constant to an input. One more color reads them all, so no output of theirs has a name.
  const auto names_of = [](const std::vector<int>& addends) {
    hhds::GraphLibrary input, output;
    auto io = input.create_io("names");
    io->add_input("d", 1);
    io->add_output("q", 2);
    io->set_bits("d", 4);
    io->set_bits("q", 4);
    auto graph = io->create_graph();
    auto all = gu::create_typed_node(*graph, Ntype_op::Xor, 4);
    int color = 0;
    for (const auto addend : addends) {
      auto sum = gu::create_typed_node(*graph, Ntype_op::Sum, 4);
      graph->get_input_pin("d").connect_sink(sum.create_sink_pin(0));
      gu::create_const(*graph, *Dlop::create_integer(addend)).connect_sink(sum.create_sink_pin(0));
      gu::set_color(sum, ++color);
      auto value = sum.create_driver_pin(0);
      gu::set_ubits(value, 4);
      value.connect_sink(all.create_sink_pin(0));
    }
    gu::set_color(all, ++color);
    auto value = all.create_driver_pin(0);
    gu::set_ubits(value, 4);
    value.connect_sink(graph->get_output_pin("q"));
    std::vector<std::string> names(addends.size());
    EXPECT_TRUE(Pass_partition::build_decomposition(
        {graph}, &output, "names", false,
        [&](const livehd::partition::Region_body& region) {
          if (region.color <= static_cast<int>(names.size())) {
            names[static_cast<size_t>(region.color - 1)] = region.body->get_name();
          }
        },
        livehd::partition::Flatten_mode::off, true));
    return names;
  };
  const auto names = names_of({3, 5, 6, 9});
  for (size_t edited = 0; edited < names.size(); ++edited) {
    std::vector<int> addends{3, 5, 6, 9};
    addends[edited] = 12;
    const auto now = names_of(addends);
    for (size_t i = 0; i < names.size(); ++i) {
      EXPECT_EQ(now[i] == names[i], i != edited) << i << " after an edit of " << edited;
    }
  }
}

TEST(PartitionColors, SharedNestedOccurrencesSurvivePersistenceAndRecoloring) {
  namespace gu = livehd::graph_util;
  hhds::GraphLibrary library;
  auto make_io = [&](const char* name, const std::vector<std::string>& outputs) {
    auto io = library.create_io(name);
    io->add_input("a", 1);
    io->add_input("b", 2);
    unsigned pid = 3;
    for (const auto& output : outputs) {
      io->add_output(output, pid++);
      io->set_bits(output, 1);
      io->set_unsign(output, true);
    }
    for (const auto* input : {"a", "b"}) {
      io->set_bits(input, 1);
      io->set_unsign(input, true);
    }
    return io;
  };
  auto leaf_io = make_io("leaf", {"y"});
  auto leaf = leaf_io->create_graph();
  auto gate = gu::create_typed_node(*leaf, Ntype_op::And, 1);
  gate.attr(hhds::attrs::name).set("gate");
  leaf->get_input_pin("a").connect_sink(gate.create_sink_pin(0));
  leaf->get_input_pin("b").connect_sink(gate.create_sink_pin(1));
  gu::set_ubits(gate.create_driver_pin(0), 1);
  gate.create_driver_pin(0).connect_sink(leaf->get_output_pin("y"));
  auto middle_io = make_io("middle", {"y", "z"});
  auto middle = middle_io->create_graph();
  auto instantiate = [&](hhds::Graph& parent, const std::shared_ptr<hhds::GraphIO>& child, const char* name) {
    auto node = gu::create_typed_node(parent, Ntype_op::Sub);
    node.set_subnode(child);
    node.attr(hhds::attrs::name).set(name);
    parent.get_input_pin("a").connect_sink(node.create_sink_pin(1));
    parent.get_input_pin("b").connect_sink(node.create_sink_pin(2));
    return node;
  };
  instantiate(*middle, leaf_io, "left").create_driver_pin(3).connect_sink(middle->get_output_pin("y"));
  instantiate(*middle, leaf_io, "right").create_driver_pin(3).connect_sink(middle->get_output_pin("z"));
  auto top_io = make_io("top", {"w", "x", "y", "z"});
  auto top = top_io->create_graph();
  auto left = instantiate(*top, middle_io, "left");
  auto right = instantiate(*top, middle_io, "right");
  left.create_driver_pin(3).connect_sink(top->get_output_pin("w"));
  left.create_driver_pin(4).connect_sink(top->get_output_pin("x"));
  right.create_driver_pin(3).connect_sink(top->get_output_pin("y"));
  right.create_driver_pin(4).connect_sink(top->get_output_pin("z"));
  if (!Pass::eprp.get_method("pass.color")) {
    Pass_color::setup();
  }
  Eprp_var var;
  var.add(top);
  var.add(middle);
  var.add(leaf);
  auto recolor = [&](const char* reuse_min_ge = "0") {
    Pass::eprp.run_method_now("pass.color", var,
                              {
                                  {         "alg",      "synth"},
                                  {         "top",        "top"},
                                  {        "hier",       "true"},
                                  {"reuse_min_ge", reuse_min_ge}
    });
  };
  auto flattened_colors = [&](hhds::GraphLibrary& lib, hhds::Graph* root) {
    std::map<std::string, int32_t> colors;
    auto flat = livehd::partition::flatten_hierarchy(root, &lib, "flat_check");
    EXPECT_NE(flat, nullptr);
    if (flat) {
      for (auto node : flat->body().nodes()) {
        if (gu::type_op_of(node) == Ntype_op::And) {
          colors.emplace(gu::node_name_of(node), gu::node_color_of(node));
        }
      }
      lib.delete_graph(flat);
      lib.delete_graphio("flat_check");
    }
    return colors;
  };
  recolor("64");
  const auto dissolved = flattened_colors(library, top.get());
  std::set<int32_t> occurrence_colors;
  for (const auto& [name, color] : dissolved) {
    EXPECT_NE(color, 0) << name;
    occurrence_colors.insert(color);
  }
  EXPECT_EQ(occurrence_colors.size(), 1) << "the four gates compute one value";
  size_t dissolved_gates = 0;
  for (auto node : top->occurrences().nodes()) {
    if (gu::type_op_of(node.base_node()) == Ntype_op::And) {
      dissolved_gates += gu::has_hier_color(node);
    }
  }
  EXPECT_EQ(dissolved_gates, 4) << "small definitions dissolve at the synthesis reuse threshold: each occurrence is colored on its own";
  recolor();
  const auto expected = flattened_colors(library, top.get());
  ASSERT_EQ(expected.size(), 4);
  std::set<int32_t> distinct;
  for (const auto& [name, color] : expected) {
    EXPECT_NE(color, 0) << name;
    distinct.insert(color);
  }
  EXPECT_EQ(distinct.size(), 1) << "a shared implementation is colored once";
  size_t occurrences = 0;
  for (auto node : top->occurrences().nodes()) {
    if (gu::type_op_of(node.base_node()) == Ntype_op::And) {
      ++occurrences;
      EXPECT_FALSE(gu::has_hier_color(node));
      EXPECT_TRUE(distinct.contains(gu::node_color_of(node)));
    }
  }
  EXPECT_EQ(occurrences, 4);
  EXPECT_TRUE(distinct.contains(gu::node_color_of(gate))) << "the definition owns the shared implementation color";
  // A preserved boundary has the Sub's call path, not just its parent's path.
  livehd::partition::Flat_origin_map opaque_origins;
  auto opaque = livehd::partition::flatten_hierarchy(top.get(), &library, "opaque_check", &opaque_origins, false, {leaf->get_gid()});
  ASSERT_NE(opaque, nullptr);
  int32_t opaque_color = 100;
  for (const auto& [node, origin] : opaque_origins) {
    if (gu::type_op_of(node) == Ntype_op::Sub) {
      origin.set_color(++opaque_color);
    }
  }
  EXPECT_EQ(opaque_color, 104);
  for (auto node : top->occurrences().nodes()) {
    if (gu::type_op_of(node.base_node()) == Ntype_op::Sub && node.get_subnode_gid() == leaf->get_gid()) {
      EXPECT_GT(gu::node_color_of(node), 100);
    }
  }
  library.delete_graph(opaque);
  library.delete_graphio("opaque_check");
  // The next virtual-flat coloring removes overrides on now-dissolved Subs.
  recolor();
  for (auto node : top->occurrences().nodes()) {
    if (gu::type_op_of(node.base_node()) == Ntype_op::Sub) {
      EXPECT_FALSE(gu::has_hier_color(node));
    }
  }
  const char* tmp = std::getenv("TEST_TMPDIR");
  auto path = std::filesystem::path(tmp ? tmp : "/tmp") / "partition_occurrence_colors";
  library.save(path.string());
  hhds::GraphLibrary loaded;
  loaded.load(path.string());
  auto loaded_top = loaded.find_io("top")->get_graph();
  EXPECT_EQ(flattened_colors(loaded, loaded_top.get()), expected);
  // Recoloring must replace, rather than accumulate, occurrence overrides.
  recolor();
  EXPECT_EQ(flattened_colors(library, top.get()), expected);
  Pass::eprp.run_method_now("pass.color", var,
                            {
                                {"alg", "clear"}
  });
  for (auto node : top->occurrences().nodes()) {
    EXPECT_FALSE(gu::has_hier_color(node));
    EXPECT_EQ(gu::node_color_of(node), 0);
  }
  for (const auto& [name, color] : flattened_colors(library, top.get())) {
    EXPECT_EQ(color, 0) << name;
  }
  std::filesystem::remove_all(path);
}

TEST(PartitionWiringContext, CopiesConstantSliceWithoutMergingOwnersAndIncludesItInPreBody) {
  namespace gu = livehd::graph_util;
  using namespace livehd::partition;
  for (const bool enabled : {false, true}) {
    hhds::GraphLibrary input, output;
    auto io = input.create_io("context");
    io->add_input("a", 1);
    io->add_output("y", 2);
    io->set_bits("a", 4);
    io->set_bits("y", 8);
    auto graph = io->create_graph();
    gu::set_ubits(graph->get_input_pin("a"), 4);
    const auto slice = gu::create_get_mask(*graph, graph->get_input_pin("a"), 0, 8);
    gu::set_bits(slice.create_driver_pin(0), 8);
    const auto consumer = gu::create_typed_node(*graph, Ntype_op::Not, 8);
    slice.create_driver_pin(0).connect_sink(consumer.create_sink_pin(0));
    consumer.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
    gu::set_color(slice, 1);
    gu::set_color(consumer, 2);
    graph->get_input_node().attr(livehd::attrs::coloring_info).set(enabled ? "{\"boundary_wiring\":true}" : "{\"boundary_wiring\":false}");
    unsigned visited = 0;
    const Body_builder hook = [&](const Region_body& rb) {
      ++visited;
      ASSERT_NE(rb.pre_body, nullptr);
      if (rb.color != 2) {
        return;
      }
      EXPECT_EQ(rb.nodes.size(), enabled ? 2U : 1U);
      ASSERT_EQ(rb.inputs.size(), 1U);
      EXPECT_EQ(rb.inputs.front().src_driver, enabled ? graph->get_input_pin("a") : slice.create_driver_pin(0));
      EXPECT_EQ(rb.inputs.front().bits, enabled ? 4 : 8);
      unsigned copies = 0;
      for (const auto node : rb.pre_body->body().nodes()) {
        if (gu::type_op_of(node) == Ntype_op::Get_mask) {
          ++copies;
          EXPECT_TRUE(gu::bit_range(node).has_value());
        }
      }
      EXPECT_EQ(copies, enabled ? 1U : 0U);
    };
    ASSERT_TRUE(Pass_partition::build_decomposition({graph}, &output, "context", false, hook, Flatten_mode::off, true));
    EXPECT_EQ(visited, 2U);
    EXPECT_EQ(gu::node_color_of(slice), 1);
    EXPECT_EQ(gu::node_color_of(consumer), 2);
    EXPECT_EQ(consumer.get_sink_pin(0).get_driver_pin(), slice.create_driver_pin(0));
  }
}

TEST(PartitionWiringContext, SourceInversionIsCopiedIntoEveryReader) {
  // `rst == 0` is the enable of every register a design resets. Each reader's region must see the reset itself.
  namespace gu = livehd::graph_util;
  using namespace livehd::partition;
  hhds::GraphLibrary input, output;
  auto io = input.create_io("inverter_context");
  io->add_input("rst", 1);
  io->add_input("wide", 2);
  io->add_output("y", 3);
  io->add_output("z", 4);
  io->add_output("n", 5);
  for (const auto* name : {"rst", "y", "z", "n"}) {
    io->set_bits(name, 1);
  }
  io->set_bits("wide", 4);
  auto graph = io->create_graph();
  gu::set_ubits(graph->get_input_pin("rst"), 1);
  gu::set_ubits(graph->get_input_pin("wide"), 4);
  const auto is_zero = [&](const char* port) {
    const auto eq = gu::create_typed_node(*graph, Ntype_op::EQ, 1);
    graph->get_input_pin(port).connect_sink(gu::setup_sink_by_name(eq, "as"));
    gu::create_const(*graph, *Dlop::create_integer(0)).connect_sink(gu::setup_sink_by_name(eq, "as"));
    gu::set_color(eq, 1);
    return eq;
  };
  const auto enable = is_zero("rst"), compare = is_zero("wide");
  const auto reader = gu::create_typed_node(*graph, Ntype_op::And, 1);
  enable.create_driver_pin(0).connect_sink(reader.create_sink_pin(0));
  compare.create_driver_pin(0).connect_sink(reader.create_sink_pin(0));
  reader.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
  compare.create_driver_pin(0).connect_sink(graph->get_output_pin("z"));
  EXPECT_TRUE(gu::is_source_inversion(enable));
  EXPECT_FALSE(gu::is_source_inversion(compare)) << "a comparison of a word is logic";
  const auto nand = gu::create_typed_node(*graph, Ntype_op::Not, 1);
  compare.create_driver_pin(0).connect_sink(nand.create_sink_pin(0));
  nand.create_driver_pin(0).connect_sink(graph->get_output_pin("n"));
  EXPECT_FALSE(gu::is_source_inversion(nand)) << "the gate that computes the value takes its inversion in";
  gu::set_color(nand, 1);
  gu::set_color(reader, 2);
  graph->get_input_node().attr(livehd::attrs::coloring_info).set("{\"boundary_wiring\":true}");
  unsigned visited = 0;
  const Body_builder hook = [&](const Region_body& rb) {
    if (rb.color != 2) {
      return;
    }
    ++visited;
    EXPECT_EQ(rb.nodes.size(), 2U);
    ASSERT_EQ(rb.inputs.size(), 2U);
    std::set<std::string> read;
    for (const auto& in : rb.inputs) {
      read.insert(in.src_driver == graph->get_input_pin("rst") ? "rst" : in.src_driver == compare.create_driver_pin(0) ? "compare" : "other");
    }
    EXPECT_EQ(read, (std::set<std::string>{"rst", "compare"}));
  };
  ASSERT_TRUE(Pass_partition::build_decomposition({graph}, &output, "inverter_context", false, hook, Flatten_mode::off, true));
  EXPECT_EQ(visited, 1U);
}

TEST(PartitionWiringContext, OrdinaryNarrowLogicSliceRemainsTheExportedInterface) {
  namespace gu = livehd::graph_util;
  using namespace livehd::partition;
  hhds::GraphLibrary input, output;
  auto io = input.create_io("narrow_context");
  io->add_input("a", 1);
  io->add_output("y", 2);
  io->set_bits("a", 8);
  io->set_bits("y", 4);
  auto graph = io->create_graph();
  gu::set_ubits(graph->get_input_pin("a"), 8);
  const auto logic = gu::create_typed_node(*graph, Ntype_op::Not, 8);
  graph->get_input_pin("a").connect_sink(logic.create_sink_pin(0));
  const auto slice = gu::create_get_mask(*graph, logic.create_driver_pin(0), 0, 4);
  gu::set_bits(slice.create_driver_pin(0), 4);
  const auto consumer = gu::create_typed_node(*graph, Ntype_op::Not, 4);
  slice.create_driver_pin(0).connect_sink(consumer.create_sink_pin(0));
  consumer.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
  gu::set_color(logic, 1);
  gu::set_color(slice, 1);
  gu::set_color(consumer, 2);
  graph->get_input_node().attr(livehd::attrs::coloring_info).set("{\"boundary_wiring\":true}");
  unsigned visited = 0;
  const Body_builder hook = [&](const Region_body& rb) {
    ++visited;
    if (rb.color == 2) {
      ASSERT_EQ(rb.nodes.size(), 1U);
      ASSERT_EQ(rb.inputs.size(), 1U);
      EXPECT_EQ(rb.inputs.front().src_driver, slice.create_driver_pin(0));
      EXPECT_EQ(rb.inputs.front().bits, 4);
    }
  };
  ASSERT_TRUE(Pass_partition::build_decomposition({graph}, &output, "narrow_context", false, hook, Flatten_mode::off, true));
  EXPECT_EQ(visited, 2U);
}

// A single-region def is emitted "as top": the region IS the def, and outputs
// driven straight by a primary input or a constant bypass the region, so the
// partitioner wires them itself after the hook returns. pass.abc's region cache
// stores the mapped def AFTER that wiring (save() copies it out of the output
// library), so a cache hit installs a body that already carries those wires.
// Wiring them again stacked a second, identical driver on the output sink: the
// warm netlist then broke the one-driver-per-sink invariant and its canonical
// digest moved, so the STA reuse tier missed on every comment-only rebuild.
TEST(PartitionAsTop, PassthroughOutputsAreWiredOnceEvenOverAPrewiredBody) {
  namespace gu = livehd::graph_util;
  using namespace livehd::partition;
  for (const bool prewired : {false, true}) {
    SCOPED_TRACE(prewired ? "hook body already carries the passthroughs" : "fresh hook body");
    hhds::GraphLibrary input, output;
    auto io = input.create_io("astop");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("y", 3);
    io->add_output("k", 4);
    io->add_output("p", 5);
    for (const auto* name : {"a", "b", "y", "p"}) {
      io->set_bits(name, 1);
    }
    io->set_bits("k", 4);
    auto graph = io->create_graph();
    auto inv = gu::create_typed_node(*graph, Ntype_op::Not, 1);
    gu::set_color(inv, 1);
    graph->get_input_pin("a").connect_sink(inv.create_sink_pin(0));
    inv.create_driver_pin(0).connect_sink(graph->get_output_pin("y"));
    gu::create_const(*graph, *Dlop::create_integer(5)).connect_sink(graph->get_output_pin("k"));
    graph->get_input_pin("b").connect_sink(graph->get_output_pin("p"));

    unsigned calls = 0;
    const Body_builder hook = [&](const Region_body& rb) {
      ++calls;
      ASSERT_EQ(rb.module_name, "astop");
      ASSERT_EQ(rb.outputs.size(), 1U);  // only `y` is the region's to drive
      auto n = gu::create_typed_node(*rb.body, Ntype_op::Not, 1);
      rb.body->get_input_pin("a").connect_sink(n.create_sink_pin(0));
      n.create_driver_pin(0).connect_sink(rb.body->get_output_pin("y"));
      if (prewired) {  // what a reused (cached) mapped body looks like
        gu::create_const(*rb.body, *Dlop::create_integer(5)).connect_sink(rb.body->get_output_pin("k"));
        rb.body->get_input_pin("b").connect_sink(rb.body->get_output_pin("p"));
      }
    };
    ASSERT_TRUE(Pass_partition::build_decomposition({graph}, &output, "astop", false, hook));
    EXPECT_EQ(calls, 1U);
    auto result = output.find_io("astop")->get_graph();
    ASSERT_TRUE(result);
    for (const auto* name : {"y", "k", "p"}) {
      EXPECT_EQ(result->get_output_pin(name).get_driver_pins().size(), 1U) << name;
    }
    auto k = result->get_output_pin("k").get_driver_pin();
    ASSERT_TRUE(k.is_const());
    EXPECT_EQ(gu::const_of(k).to_just_i64(), 5);
    EXPECT_EQ(result->get_output_pin("p").get_driver_pin(), result->get_input_pin("b"));
  }
}

// A definition cut out as one region keeps its color on the boundary and none on its gates. Gates that share only an
// input stay in one body there, where a definition without any color still splits them.
TEST(PartitionColors, ARegionWithItsColorOnTheBoundaryStaysWhole) {
  namespace gu = livehd::graph_util;
  using namespace livehd::partition;
  for (const bool region : {false, true}) {
    SCOPED_TRACE(region ? "color on the boundary" : "no color");
    hhds::GraphLibrary input, output;
    auto io = input.create_io("lanes");
    io->add_input("a", 1);
    io->add_input("b", 2);
    io->add_output("sum", 3);
    io->add_output("carry", 4);
    for (const auto* name : {"a", "b", "sum", "carry"}) {
      io->set_bits(name, 1);
    }
    auto graph = io->create_graph();
    for (const auto& [op, name] : {
             std::pair{Ntype_op::Xor,   "sum"},
             std::pair{Ntype_op::And, "carry"}
    }) {
      auto gate = gu::create_typed_node(*graph, op, 1);
      graph->get_input_pin("a").connect_sink(gate.create_sink_pin(0));
      graph->get_input_pin("b").connect_sink(gate.create_sink_pin(0));
      gate.create_driver_pin(0).connect_sink(graph->get_output_pin(name));
    }
    if (region) {
      gu::set_color(graph->get_input_node(), 7);
    }
    std::vector<size_t> outputs;
    const Body_builder hook = [&](const Region_body& rb) { outputs.push_back(rb.outputs.size()); };
    ASSERT_TRUE(Pass_partition::build_decomposition({graph}, &output, "lanes", false, hook));
    EXPECT_EQ(outputs, region ? std::vector<size_t>{2} : (std::vector<size_t>{1, 1}));
  }
}

// Anonymous feedback lanes have the same bounded producer shape. Their declared
// consumers still identify the outputs across a different allocation order.
TEST(PartitionReuse, NamedConsumersDisambiguateFeedbackOutputs) {
  namespace gu = livehd::graph_util;
  std::vector<std::map<std::string, std::string>> runs;
  for (int reverse = 0; reverse < 2; ++reverse) {
    hhds::GraphLibrary input, output;
    auto io = input.create_io("feedback");
    io->add_input("clock", 1);
    io->add_output("left", 2);
    io->add_output("right", 3);
    for (const auto* name : {"clock", "left", "right"}) {
      io->set_bits(name, 1);
      io->set_unsign(name, true);
    }
    auto graph = io->create_graph();
    auto clock_node = gu::create_typed_node(*graph, Ntype_op::Not, 1);
    gu::set_color(clock_node, 1);
    graph->get_input_pin("clock").connect_sink(clock_node.create_sink_pin(0));
    auto clock = clock_node.create_driver_pin(0);
    gu::set_ubits(clock, 1);
    for (int index = 0; index < 2; ++index) {
      const int lane = reverse ? 1 - index : index;
      auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, 1);
      gu::set_color(flop, 1);
      auto pin = flop.create_driver_pin(0);
      gu::set_ubits(pin, 1);
      pin.connect_sink(flop.create_sink_pin(3));  // self-retaining anonymous state
      clock.connect_sink(flop.create_sink_pin(2));
      for (int depth = 0; depth < 20; ++depth) {
        auto node = gu::create_typed_node(*graph, Ntype_op::Not, 1);
        gu::set_color(node, 1);
        pin.connect_sink(node.create_sink_pin(0));
        pin = node.create_driver_pin(0);
        gu::set_ubits(pin, 1);
      }
      auto consumer = gu::create_typed_node(*graph, Ntype_op::Not, 1);
      gu::set_color(consumer, 2);
      consumer.attr(hhds::attrs::name).set(lane ? "sink_right" : "sink_left");
      pin.connect_sink(consumer.create_sink_pin(0));
      auto result = consumer.create_driver_pin(0);
      gu::set_ubits(result, 1);
      result.connect_sink(graph->get_output_pin(lane ? "right" : "left"));
    }
    std::map<std::string, std::string> names;
    unsigned calls = 0;
    ASSERT_TRUE(Pass_partition::build_decomposition(
        {graph}, &output, "feedback", false,
        [&](const livehd::partition::Region_body& region) {
          if (region.color != 1) {
            return;
          }
          ++calls;
          EXPECT_TRUE(region.reuse_eligible);
          ASSERT_EQ(region.outputs.size(), 2U);
          for (const auto& port : region.outputs) {
            for (const auto& edge : port.src_driver.out_edges()) {
              auto consumer = edge.sink.get_master_node();
              if (gu::node_color_of(consumer) == 2) {
                names.emplace(std::string{gu::node_name_of(consumer)}, port.name);
              }
            }
          }
        },
        livehd::partition::Flatten_mode::off, true));
    EXPECT_EQ(calls, 1U);
    EXPECT_EQ(names.size(), 2U);
    EXPECT_NE(names["sink_left"], names["sink_right"]);
    runs.push_back(std::move(names));
  }
  EXPECT_EQ(runs[0], runs[1]);
}

// The operands of a sum look alike inside its region. What another region reads of one of them must not reorder them: the
// cached netlist of the sum goes by the order of its ports.
TEST(PartitionReuse, OtherReadersOfAnInputDoNotReorderThePorts) {
  namespace gu = livehd::graph_util;
  std::set<std::vector<std::string>> orders;
  const std::vector readers{Ntype_op::Not, Ntype_op::Ror, Ntype_op::Sum, Ntype_op::And, Ntype_op::Xor, Ntype_op::Or, Ntype_op::Mult, Ntype_op::EQ};
  for (size_t i = 0; i < 2 * readers.size(); ++i) {
    const std::string_view read = i % 2 ? "right" : "left";
    hhds::GraphLibrary input, output;
    auto io = input.create_io("operands");
    io->add_input("d", 1);
    io->add_output("sum", 2);
    io->add_output("other", 3);
    for (const auto* name : {"d", "sum", "other"}) {
      io->set_bits(name, 4);
      io->set_unsign(name, true);
    }
    auto graph = io->create_graph();
    auto sum = gu::create_typed_node(*graph, Ntype_op::Sum, 5);
    gu::set_color(sum, 1);
    sum.create_driver_pin(0).connect_sink(graph->get_output_pin("sum"));
    auto other = gu::create_typed_node(*graph, readers[i / 2], 4);
    gu::set_color(other, 2);
    other.create_driver_pin(0).connect_sink(graph->get_output_pin("other"));
    for (const auto* name : {"left", "right"}) {
      auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, 4);
      gu::set_color(flop, 3);
      flop.attr(hhds::attrs::name).set(name);
      graph->get_input_pin("d").connect_sink(flop.create_sink_pin(3));
      auto q = flop.create_driver_pin(0);
      gu::set_ubits(q, 4);
      q.connect_sink(sum.create_sink_pin(0));
      if (name == read) {
        q.connect_sink(other.create_sink_pin(0));
      }
    }
    std::vector<std::string> order;
    ASSERT_TRUE(Pass_partition::build_decomposition(
        {graph}, &output, "operands", false,
        [&](const livehd::partition::Region_body& region) {
          if (region.color == 1) {
            EXPECT_TRUE(region.reuse_eligible);
            for (const auto& port : region.inputs) {
              order.emplace_back(gu::node_name_of(port.src_driver.get_master_node()));
            }
          }
        },
        livehd::partition::Flatten_mode::off, true));
    ASSERT_EQ(order.size(), 2U);
    orders.insert(std::move(order));
  }
  EXPECT_EQ(orders.size(), 1U);
}

// Without named consumers or another stable anchor, feedback lanes remain
// indistinguishable. A structural cache match cannot justify guessing a stitch.
TEST(PartitionReuse, AnonymousFeedbackBoundariesRemainIneligible) {
  namespace gu = livehd::graph_util;
  hhds::GraphLibrary input, output;
  auto io = input.create_io("symmetric_feedback");
  io->add_input("clock", 1);
  io->add_output("y", 2);
  io->set_bits("clock", 1);
  io->set_bits("y", 1);
  auto graph = io->create_graph();
  graph->get_input_pin("clock").connect_sink(graph->get_output_pin("y"));
  auto clock_node = gu::create_typed_node(*graph, Ntype_op::Not, 1);
  gu::set_color(clock_node, 1);
  graph->get_input_pin("clock").connect_sink(clock_node.create_sink_pin(0));
  auto clock = clock_node.create_driver_pin(0);
  gu::set_ubits(clock, 1);
  for (int lane = 0; lane < 2; ++lane) {
    auto flop = gu::create_typed_node(*graph, Ntype_op::Flop, 1);
    gu::set_color(flop, 1);
    auto pin = flop.create_driver_pin(0);
    gu::set_ubits(pin, 1);
    pin.connect_sink(flop.create_sink_pin(3));
    clock.connect_sink(flop.create_sink_pin(2));
    for (int depth = 0; depth < 20; ++depth) {
      auto node = gu::create_typed_node(*graph, Ntype_op::Not, 1);
      gu::set_color(node, 1);
      pin.connect_sink(node.create_sink_pin(0));
      pin = node.create_driver_pin(0);
      gu::set_ubits(pin, 1);
    }
    auto consumer = gu::create_typed_node(*graph, Ntype_op::Not, 1);
    gu::set_color(consumer, 2);
    pin.connect_sink(consumer.create_sink_pin(0));
    auto result = consumer.create_driver_pin(0);
    gu::set_ubits(result, 1);
    result.connect_sink(flop.create_sink_pin(4));
  }
  unsigned refused = 0;
  ASSERT_TRUE(Pass_partition::build_decomposition(
      {graph}, &output, "symmetric_feedback", false,
      [&](const livehd::partition::Region_body& region) {
        if (region.color == 1) {
          ++refused;
          EXPECT_FALSE(region.reuse_eligible);
          EXPECT_EQ(region.pre_body, nullptr);
        }
      },
      livehd::partition::Flatten_mode::off, true));
  EXPECT_EQ(refused, 1U);
}
