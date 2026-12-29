// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "mapped_graph.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <stdexcept>

#include "attr_carry.hpp"
#include "attrs.hpp"
#include "gtest/gtest.h"
#include "node_util.hpp"

namespace livehd::physical {
TEST(MappedGraph, ImportPreservesSignalConnectivityAndUnusedCells) {
  Technology tech;
  tech.macros["INV"].pins["A"].direction = "INPUT";
  tech.macros["INV"].pins["Y"].direction = "OUTPUT";
  Floorplan fp;
  fp.design = "exact";
  fp.components.push_back({"inv", "INV", {}});
  fp.components.push_back({"unused", "INV", {}});
  Terminal input, output;
  input.name = "a";
  input.direction = "INPUT";
  output.name = "y";
  output.direction = "OUTPUT";
  fp.terminals = {input, output};
  fp.nets = {
      { "in", {{"PIN", "a"}, {"inv", "A"}}},
      {"out", {{"inv", "Y"}, {"PIN", "y"}}}
  };
  hhds::GraphLibrary library;
  const auto graph = mapped_graph(library, fp, tech);
  std::set<std::string> cells;
  for (auto node : graph->body().nodes()) {
    if (node.get_debug_nid() != hhds::Graph::INPUT_NODE && node.get_debug_nid() != hhds::Graph::OUTPUT_NODE) {
      cells.emplace(node.get_name());
    }
  }
  EXPECT_EQ(cells, (std::set<std::string>{"inv", "unused"}));
  const auto drivers = graph->get_output_pin("y").get_driver_pins();
  ASSERT_EQ(drivers.size(), 1);
  EXPECT_EQ(drivers.front().get_master_node().get_name(), "inv");
  const auto source = drivers.front().get_master_node().get_sink_pin("A").get_driver_pins();
  ASSERT_EQ(source.size(), 1);
  EXPECT_EQ(source.front(), graph->get_input_pin("a"));
  const auto copied = library.create_io("copy")->create_graph();
  for (const auto node : graph->body().nodes()) {
    const auto open = node.attr(livehd::attrs::physical_open_inputs);
    if (node.get_name() == "unused") {
      ASSERT_TRUE(open.has());
      EXPECT_EQ(open.get(), (std::vector<std::string>{"A"}));
      // The annotation must follow physical graph reconstruction, too.
      auto clone = livehd::graph_util::create_typed_node(*copied, Ntype_op::Sub);
      clone.set_subnode(node.get_subnode_io());
      livehd::graph_util::carry_node_attrs(node, clone);
      EXPECT_EQ(clone.attr(livehd::attrs::physical_open_inputs).get(), open.get());
    } else {
      EXPECT_FALSE(open.has());
    }
  }
  const auto saved = std::filesystem::path(std::getenv("TEST_TMPDIR")) / "open_inputs";
  library.save(saved.string());
  hhds::GraphLibrary restored;
  restored.load(saved.string());
  bool found = false;
  for (const auto node : restored.find_io("exact")->get_graph()->body().nodes()) {
    if (node.get_name() == "unused") {
      ASSERT_TRUE(node.attr(livehd::attrs::physical_open_inputs).has());
      EXPECT_EQ(node.attr(livehd::attrs::physical_open_inputs).get(), (std::vector<std::string>{"A"}));
      found = true;
    }
  }
  EXPECT_TRUE(found);
  std::filesystem::remove_all(saved);
}
TEST(MappedGraph, CellsOfOneMacroHaveTheirOwnPins) {
  Technology tech;
  auto& pins = tech.macros["NAND2"].pins;
  pins["A"].direction = pins["B"].direction = "INPUT";
  pins["VDD"].direction = "INOUT";
  pins["Y"].direction = "OUTPUT";
  Floorplan fp;
  for (const auto* name : {"none", "both", "a", "b"}) {
    fp.components.push_back({name, "NAND2", {}});
  }
  Terminal input;
  input.name = "in";
  input.direction = "INPUT";
  fp.terminals = {input};
  fp.nets = {
      {"in", {{"b", "B"}, {"PIN", "in"}, {"both", "B"}, {"a", "A"}, {"both", "A"}}}
  };
  hhds::GraphLibrary library;
  for (const auto* design : {"first", "second"}) {  // the second one finds the macro in the library
    fp.design = design;
    const auto graph = mapped_graph(library, fp, tech);
    std::set<std::string> open, driven;
    for (auto node : graph->body().nodes()) {
      const std::string name(node.get_name());
      if (const auto unused = node.attr(livehd::attrs::physical_open_inputs); unused.has()) {
        for (const auto& pin : unused.get()) {
          open.insert(name + ":" + pin);
        }
      }
      if (livehd::graph_util::is_type_sub(node)) {
        for (const auto* pin : {"A", "B"}) {
          if (std::ranges::contains(fp.nets.front().connections, Connection{name, pin})) {
            const auto drivers = node.get_sink_pin(pin).get_driver_pins();
            EXPECT_TRUE(drivers.size() == 1 && drivers.front() == graph->get_input_pin("in")) << name << ":" << pin;
            driven.insert(name + ":" + pin);
          }
        }
      }
    }
    EXPECT_EQ(open, (std::set<std::string>{"a:B", "b:A", "none:A", "none:B"}));
    EXPECT_EQ(driven.size(), 4u);
  }
  fp.design = "power";
  fp.nets.front().connections.push_back({"a", "VDD"});
  EXPECT_THROW(mapped_graph(library, fp, tech), std::runtime_error);
  fp.design = "unknown";
  fp.nets.front().connections.back() = {"missing", "A"};
  EXPECT_THROW(mapped_graph(library, fp, tech), std::out_of_range);
}
TEST(MappedGraph, UndrivenSignalNetIsRejectedInsteadOfDropped) {
  Floorplan fp;
  fp.design = "undriven";
  Terminal output;
  output.name = "y";
  output.direction = "OUTPUT";
  fp.terminals = {output};
  fp.nets = {
      {"missing_driver", {{"PIN", "y"}}}
  };
  hhds::GraphLibrary library;
  EXPECT_THROW(mapped_graph(library, fp, {}), std::runtime_error);
}
TEST(MappedGraph, MultiplePhysicalDriversAreRejected) {
  Floorplan fp;
  fp.design = "multiple";
  for (const auto* name : {"a", "b"}) {
    Terminal input;
    input.name = name;
    input.direction = "INPUT";
    fp.terminals.push_back(input);
  }
  fp.nets = {
      {"shorted_inputs", {{"PIN", "a"}, {"PIN", "b"}}}
  };
  hhds::GraphLibrary library;
  EXPECT_THROW(mapped_graph(library, fp, {}), std::runtime_error);
}
TEST(MappedGraph, PhysicalOwnerRetainsAmbiguousNets) {
  Floorplan fp;
  fp.design = "physical_only";
  for (const auto* name : {"a", "b", "y", "z"}) {
    Terminal port;
    port.name = name;
    port.direction = (port.name == "a" || port.name == "b") ? "INPUT" : "OUTPUT";
    fp.terminals.push_back(port);
  }
  fp.nets = {
      {"undriven",                             {{"PIN", "y"}}},
      {"multiple", {{"PIN", "a"}, {"PIN", "b"}, {"PIN", "z"}}}
  };
  hhds::GraphLibrary library;
  std::vector<Net> unresolved;
  auto graph = mapped_graph(library, fp, {}, &unresolved);
  ASSERT_TRUE(graph);
  EXPECT_TRUE(graph->get_output_pin("z").get_driver_pins().empty());
  EXPECT_EQ(unresolved, fp.nets);
}
}  // namespace livehd::physical
