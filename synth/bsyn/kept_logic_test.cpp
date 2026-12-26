// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "kept_logic.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <map>
#include <random>

#include "absl/container/flat_hash_map.h"
#include "cell.hpp"
#include "hhds/attrs/name.hpp"
#include "node_util.hpp"
#include "pass/synth/cell_netlist.hpp"
#include "pass/tmap/test_library.hpp"

namespace livehd::bsyn {
namespace {
namespace gu = graph_util;
using Library = hhds::GraphLibrary;
using Names = std::vector<std::string>;

// A cell drives the wire of its name, and a second output the one with `'` behind it. `net`: it took the place of this one.
struct Cell {
  std::string name, type;
  Names inputs;
  std::string net = {};
};
struct Netlist {
  Names inputs;
  std::vector<std::pair<std::string, std::string>> outputs;  // port, wire
  std::vector<Cell> cells;
  std::vector<std::pair<std::string, Names>> buses = {};  // port, wires with the highest bit first
};

const tmap::Match_library& gates() {
  static const auto library = [] {
    const auto add = [](std::string& text, const std::string& more) { text.insert(text.rfind('}'), more); };
    auto rich = tmap::test::rich_library(), text = tmap::test::sized_library();
    add(text, rich.substr(rich.find('\n') + 1, rich.rfind('}') - rich.find('\n') - 1));
    // A cell with two outputs counts only with its timing.
    auto both = tmap::test::timed_cell("HALF", 5, 1, {"A", "B"}, {10, 10}, 4, "A^B"), carry = tmap::test::timed_cell("C", 5, 1, {"A", "B"}, {10, 10}, 4, "A&B");
    carry = carry.substr(carry.find("pin(Y)"));
    add(both, "pin(C)" + carry.substr(6, carry.rfind('}') - 6));
    add(text, both);
    const auto file = std::filesystem::path(testing::TempDir()) / "kept_logic.lib";
    std::ofstream(file) << text;
    std::string why;
    auto cells = tmap::shared_match_library(file.string(), why, true);
    return cells ? cells : throw std::runtime_error(why);
  }();
  return *library;
}
const std::vector<std::vector<liberty::Dff_cell>>& registers() {
  static const std::vector<std::vector<liberty::Dff_cell>> ladders{
      {{.name = "DFFx1", .d_pin = "D", .clk_pin = "CLK", .q_pin = "Q"}, {.name = "DFFx2", .d_pin = "D", .clk_pin = "CLK", .q_pin = "Q"}}
  };
  return ladders;
}

struct Master {
  Names inputs, outputs;
  std::function<std::shared_ptr<hhds::GraphIO>(Library&)> declare;
  std::function<bool(unsigned row, size_t output)> value;  // none: a register
};
Master master(std::string_view name) {
  for (const auto& dff : registers().front()) {
    if (dff.name == name) {
      return {{dff.d_pin, dff.clk_pin}, {dff.q_pin}, [&dff](Library& library) { return liberty::create_dff_io(library, dff); }, {}};
    }
  }
  for (const auto& pair : gates().pairs()) {
    if (pair.name == name) {
      return {pair.inputs,
              {pair.lanes[0].output, pair.lanes[1].output},
              [&pair](Library& library) { return tmap::declare_pair(library, pair); },
              [&pair](unsigned row, size_t output) { return ((pair.lanes[output].truth >> row) & 1U) != 0; }};
    }
  }
  const auto& cells = gates().cells();
  for (uint32_t id = 0; id < cells.size(); ++id) {
    if (const auto& type = cells.type(id); type.name == name) {
      return {type.inputs, {type.output}, [&type](Library& library) { return synth::declare_cell(library, type).io; }, [&type](unsigned row, size_t) {
                return type.evaluate(row);
              }};
    }
  }
  throw std::runtime_error("no cell " + std::string(name));
}

std::shared_ptr<hhds::Graph> build(Library& library, const std::string& name, const Netlist& netlist) {
  auto io = library.create_io(name);
  hhds::Port_id port = 1;
  for (const auto& input : netlist.inputs) {
    io->add_input(input, port++);
    io->set_bits(input, 1);
  }
  for (const auto& output : netlist.outputs) {
    io->add_output(output.first, port++);
    io->set_bits(output.first, 1);
  }
  for (const auto& bus : netlist.buses) {
    io->add_output(bus.first, port++);
    io->set_bits(bus.first, static_cast<int32_t>(bus.second.size()));
  }
  auto graph = io->create_graph();
  std::map<std::string, hhds::Pin_class> wires;
  for (const auto& input : netlist.inputs) {
    wires[input] = graph->get_input_pin(input);
  }
  std::vector<hhds::Node_class> nodes;
  for (const auto& cell : netlist.cells) {
    const auto type = master(cell.type);
    auto node = nodes.emplace_back(gu::create_typed_node(*graph, Ntype_op::Sub));
    node.set_subnode(type.declare(library));
    node.attr(hhds::attrs::name).set(cell.name);
    for (size_t i = 0; i < type.outputs.size(); ++i) {
      auto output = node.create_driver_pin(type.outputs[i]);
      gu::set_ubits(output, 1);
      if (!cell.net.empty()) {
        output.attr(attrs::mapped_net).set(cell.net + std::string(i, '\''));
      }
      wires[cell.name + std::string(i, '\'')] = output;
    }
  }
  for (size_t i = 0; i < nodes.size(); ++i) {
    const auto& cell = netlist.cells[i];
    const auto type = master(cell.type);
    for (size_t pin = 0; pin < cell.inputs.size(); ++pin) {
      wires.at(cell.inputs[pin]).connect_sink(nodes[i].create_sink_pin(type.inputs[pin]));
    }
  }
  for (const auto& [output, wire] : netlist.outputs) {
    wires.at(wire).connect_sink(graph->get_output_pin(output));
  }
  for (const auto& [output, bits] : netlist.buses) {
    auto collect = gu::create_typed_node(*graph, Ntype_op::Concat);
    for (size_t i = 0; i < bits.size(); ++i) {
      wires.at(bits[i]).connect_sink(collect.create_sink_pin(static_cast<hhds::Port_id>(2 * i)));
      gu::create_const(*graph, *Dlop::create_integer(1)).connect_sink(collect.create_sink_pin(static_cast<hhds::Port_id>(2 * i + 1)));
    }
    auto bus = collect.create_driver_pin(0);
    gu::set_ubits(bus, static_cast<int32_t>(bits.size()));
    bus.connect_sink(graph->get_output_pin(output));
  }
  return graph;
}

// Each output and what each register reads, for all patterns of the inputs and registers. Read from the graph alone.
std::map<std::string, std::vector<bool>> behavior(hhds::Graph& graph) {
  Names sources;
  for (const auto& input : graph.get_io()->get_input_pin_decls()) {
    sources.push_back(input.name);
  }
  std::map<std::string, hhds::Pin_class> observed;
  for (const auto& output : graph.get_io()->get_output_pin_decls()) {
    const auto driver = graph.get_output_pin(output.name).get_driver_pin();
    if (driver.is_const() || gu::is_graph_input_pin(driver) || gu::type_op_of(driver.get_master_node()) != Ntype_op::Concat) {
      observed[output.name] = driver;
      continue;
    }
    const auto lanes = gu::concat_lanes(driver.get_master_node());
    EXPECT_EQ(static_cast<int32_t>(lanes.size()), graph.get_io()->get_bits(output.name)) << output.name;
    for (const auto& lane : lanes) {
      observed[std::format("{}[{}]", output.name, lane.offset)] = lane.value;
    }
  }
  const auto name_of = [](const hhds::Node_class& node) { return "register " + std::string(node.get_name()); };
  for (const auto node : graph.body().nodes()) {
    if (const auto io = node.get_subnode_io(); io && !master(io->get_name()).value) {
      sources.push_back(name_of(node));
      observed[sources.back()] = node.get_sink_pin("D").get_driver_pin();
    }
  }
  std::ranges::sort(sources);
  std::map<std::string, std::vector<bool>> result;
  for (unsigned pattern = 0; pattern < (1U << sources.size()); ++pattern) {
    absl::flat_hash_map<hhds::Class_index, bool> known;
    const auto value = [&](const auto& self, const hhds::Pin_class& pin) -> bool {
      if (pin.is_const()) {
        return pin.is_known_true();
      }
      if (const auto at = known.find(pin.get_class_index()); at != known.end()) {
        return at->second;
      }
      const auto source = [&](const std::string& name) { return ((pattern >> (std::ranges::find(sources, name) - sources.begin())) & 1U) != 0; };
      bool one = false;
      if (gu::is_graph_input_pin(pin)) {
        one = source(std::string(pin.get_pin_name()));
      } else {
        const auto node = pin.get_master_node();
        const auto type = master(node.get_subnode_io()->get_name());
        if (!type.value) {
          one = source(name_of(node));
        } else {
          unsigned row = 0;
          for (unsigned i = 0; i < type.inputs.size(); ++i) {
            row |= static_cast<unsigned>(self(self, node.get_sink_pin(type.inputs[i]).get_driver_pin())) << i;
          }
          one = type.value(row, std::ranges::find(type.outputs, pin.get_pin_name()) - type.outputs.begin());
        }
      }
      return known[pin.get_class_index()] = one;
    };
    for (const auto& [name, pin] : observed) {
      result[name].push_back(value(value, pin));
    }
  }
  return result;
}

// Name -> type of each cell.
std::map<std::string, std::string> cells_of(hhds::Graph& graph) {
  std::map<std::string, std::string> cells;
  for (const auto node : graph.body().nodes()) {
    if (const auto io = node.get_subnode_io()) {
      EXPECT_TRUE(cells.emplace(node.get_name(), io->get_name()).second) << node.get_name();
    }
  }
  return cells;
}

struct Run {
  std::optional<Kept_logic> kept;
  std::map<std::string, std::string> cells;
  std::map<std::string, std::string> nets;  // cell -> the net it says it drives
};
Run run(const Netlist& mapped, const Netlist& finished, const Netlist& now) {
  Library library, before;
  const auto graph = build(library, "m", now), old = build(before, "m", mapped), done = build(before, "f", finished);
  EXPECT_EQ(behavior(*old), behavior(*done)) << "the test itself is wrong";
  const auto wanted = behavior(*graph);
  Run result;
  result.kept = keep_logic(library, *graph, *old, *done, Cell_functions(gates()), registers());
  EXPECT_EQ(behavior(*graph), wanted);
  result.cells = cells_of(*graph);
  for (const auto node : graph->body().nodes()) {
    if (const auto io = node.get_subnode_io()) {
      result.nets.emplace(node.get_name(), synth::mapped_net_of(node.get_driver_pin(master(io->get_name()).outputs.front())));
    }
  }
  return result;
}

// y = !(!(a b) !(c d)) = a b | c d. The rounds built it from other cells. z reads y.
const Netlist kMapped{
    {"a", "b", "c", "d", "e"},
    {{"y", "g2"}, {"z", "g4"}},
    {{"g0", "NAND2", {"a", "b"}}, {"g1", "NAND2", {"c", "d"}}, {"g2", "NAND2", {"g0", "g1"}}, {"g3", "XOR2", {"d", "e"}}, {"g4", "AND2", {"g2", "g3"}}}
};
const Netlist kFinished{
    {"a", "b", "c", "d", "e"},
    {{"y", "bs1_1"}, {"z", "g4"}},
    {{"g1", "NAND2_BIG", {"c", "d"}},
     {"bs1_0", "INV", {"g1"}},
     {"bs1_2", "AOI21", {"a", "b", "bs1_0"}},
     {"bs1_1", "INV", {"bs1_2"}, "g2"},
     {"g3", "XOR2", {"d", "e"}},
     {"xf9", "BUF", {"g3"}},
     {"g4", "AND2", {"bs1_1", "xf9"}}}
};

TEST(KeptLogic, AModuleWithoutAnEditTakesBackAllOfIt) {
  const auto result = run(kMapped, kFinished, kMapped);
  ASSERT_TRUE(result.kept);
  EXPECT_FALSE(result.kept->exceeds_area);
  EXPECT_EQ(result.kept->kept, 7u);
  EXPECT_EQ(result.kept->fresh, 0u);
  EXPECT_EQ(result.kept->settled.size(), 7u);
  std::map<std::string, unsigned> types;
  for (const auto& [name, type] : result.cells) {
    ++types[type];
  }
  EXPECT_EQ(types, (std::map<std::string, unsigned>{{"AND2", 1}, {"AOI21", 1}, {"BUF", 1}, {"INV", 2}, {"NAND2_BIG", 1}, {"XOR2", 1}}));
}

TEST(KeptLogic, ExposingAnAbsorbedGateCostsArea) {
  // The finished AOI absorbed g0. An extra output needs a separate copy
  // of g0 in the mixed netlist, while a new mapping already has it.
  auto now = kMapped;
  now.outputs.emplace_back("w", "g0");
  const auto result = run(kMapped, kFinished, now);
  ASSERT_TRUE(result.kept);
  EXPECT_GT(result.kept->kept, 0u);
  EXPECT_GT(result.kept->fresh, 0u);
  EXPECT_TRUE(result.kept->exceeds_area);
}

TEST(KeptLogic, TheLogicBesideAnEditStaysFinished) {
  auto now = kMapped;
  now.cells[3].type = "NAND2";  // z = y !(d e)
  const auto result = run(kMapped, kFinished, now);
  ASSERT_TRUE(result.kept);
  // The cell that the edit changed is the only one of this mapping. The buffer behind the old one served nothing else.
  EXPECT_EQ(result.kept->fresh, 1u);
  EXPECT_EQ(result.cells.at("g3"), "NAND2");
  EXPECT_EQ(result.cells.at("g1"), "NAND2_BIG");
  EXPECT_EQ(std::ranges::count(result.cells, "AOI21", &std::pair<const std::string, std::string>::second), 1);
}

TEST(KeptLogic, TheCellsBehindAnEditKeepTheirForm) {
  auto now = kMapped;
  now.cells[1].type = "NOR2";  // y = !(!(a b) !(c | d)): another function, but g2 still reads g0 and g1
  auto finished = kFinished;
  finished.cells[6].type = "AND2";
  const auto result = run(kMapped, finished, now);
  ASSERT_TRUE(result.kept);
  EXPECT_EQ(result.cells.at("g1"), "NOR2");
  EXPECT_EQ(std::ranges::count(result.cells, "AOI21", &std::pair<const std::string, std::string>::second), 1);
  EXPECT_EQ(result.kept->fresh, 1u);
}

TEST(KeptLogic, ACellThatAbsorbedTheEditedOneIsNotUsed) {
  // The rounds merged g0 and g1 into one cell, so the net of g1 is gone.
  const Netlist merged{
      kMapped.inputs,
      {{"y", "bs0_1"}, {"z", "g4"}},
      {{"bs0_2", "NAND2", {"c", "d"}}, {"bs0_0", "NAND2", {"a", "b"}}, {"bs0_1", "NAND2", {"bs0_0", "bs0_2"}, "g2"}, {"g3", "XOR2", {"d", "e"}}, {"g4", "AND2", {"bs0_1", "g3"}}}
  };
  auto now = kMapped;
  now.cells[1].type = "NOR2";
  const auto result = run(kMapped, merged, now);
  ASSERT_TRUE(result.kept);
  EXPECT_EQ(result.cells.at("g1"), "NOR2");
  EXPECT_EQ(result.cells.at("g2"), "NAND2");
}

TEST(KeptLogic, ACellSaysWhichNetOfThisMappingItDrives) {
  // One cell more in front moves all names of the mapping.
  auto now = kMapped;
  now.inputs.push_back("f");
  now.outputs.emplace_back("w", "g0");
  now.cells = {{"g0", "NOR2", {"e", "f"}},   {"g1", "NAND2", {"a", "b"}}, {"g2", "NAND2", {"c", "d"}},
               {"g3", "NAND2", {"g1", "g2"}}, {"g4", "XOR2", {"d", "e"}},  {"g5", "AND2", {"g3", "g4"}}};
  now.outputs[0].second = "g3";
  now.outputs[1].second = "g5";
  auto mapped = kMapped, finished = kFinished;
  mapped.inputs.push_back("f");
  finished.inputs.push_back("f");
  mapped.outputs.emplace_back("w", "f");
  finished.outputs.emplace_back("w", "f");
  const auto result = run(mapped, finished, now);
  ASSERT_TRUE(result.kept);
  EXPECT_EQ(result.kept->fresh, 1u);
  EXPECT_EQ(result.cells.at("g3"), "INV");  // it drives what g3 of this mapping does
  EXPECT_EQ(result.cells.at("g5"), "AND2");
  EXPECT_EQ(result.cells.at("g2"), "NAND2_BIG");
  for (const auto& [cell, net] : result.nets) {
    EXPECT_EQ(cell, net);
  }
}

TEST(KeptLogic, AWrongNameCostsTheCellAlone) {
  auto finished = kFinished;
  finished.cells[2].net = "g4";  // it computes something else
  const auto result = run(kMapped, finished, kMapped);
  ASSERT_TRUE(result.kept);
  EXPECT_GT(result.kept->kept, 0u);
}

// y = r0 & e and z = !r1, with the inputs of the registers in front. The edit changes what r1 reads, or takes it away.
const Netlist kRegisters{
    {"a", "b", "c", "e", "clk"},
    {{"y", "g2"}, {"z", "g3"}},
    {{"g0", "NAND2", {"a", "b"}}, {"g1", "NAND2", {"b", "c"}}, {"r0", "DFFx1", {"g0", "clk"}}, {"r1", "DFFx1", {"g1", "clk"}}, {"g2", "AND2", {"r0", "e"}}, {"g3", "INV", {"r1"}}}
};
Netlist finished_registers() {
  auto netlist = kRegisters;
  netlist.cells[0].type = "NAND2_BIG";
  netlist.cells[2].type = netlist.cells[3].type = "DFFx2";
  netlist.cells[4] = {"bs7", "NOR2", {"bs8", "bs9"}, "g2"};
  netlist.outputs[0].second = "bs7";
  netlist.cells.push_back({"bs8", "INV", {"r0"}});
  netlist.cells.push_back({"bs9", "INV", {"e"}});
  return netlist;
}

TEST(KeptLogic, AnExplicitRegisterKeepsItsMaster) {
  Library library, before;
  auto finished = kRegisters;
  finished.cells[2].type = finished.cells[3].type = "DFFx2";
  const auto graph = build(library, "m", kRegisters), old = build(before, "m", kRegisters), done = build(before, "f", finished);
  for (const auto node : graph->body().nodes()) {
    if (node.get_name() == "r0") {
      node.attr(attrs::user_cell).set({});
    }
  }
  ASSERT_TRUE(keep_logic(library, *graph, *old, *done, Cell_functions(gates()), registers()));
  const auto cells = cells_of(*graph);
  EXPECT_EQ(cells.at("r0"), "DFFx1");
  EXPECT_EQ(cells.at("r1"), "DFFx2");
}

TEST(KeptLogic, RegistersKeepTheirStrength) {
  auto now = kRegisters;
  now.cells[1].type = "NOR2";
  now.cells.push_back({"r2", "DFFx1", {"g1", "clk"}});  // a new one
  now.outputs.emplace_back("w", "r2");
  auto old = kRegisters, finished = finished_registers();
  for (auto* netlist : {&old, &finished}) {
    netlist->outputs.emplace_back("w", "e");
  }
  const auto result = run(old, finished, now);
  ASSERT_TRUE(result.kept);
  EXPECT_EQ(result.kept->fresh, 1u);
  EXPECT_EQ(result.cells, (std::map<std::string, std::string>{
                              {"g0", "NAND2_BIG"},
                              {"g1", "NOR2"},
                              {"g2", "NOR2"},
                              {"g3", "INV"},
                              {"r0", "DFFx2"},
                              {"r1", "DFFx2"},
                              {"r2", "DFFx1"},
                              {result.cells.lower_bound("k")->first, "INV"},
                              {std::prev(result.cells.lower_bound("r"))->first, "INV"}
  }));
}

TEST(KeptLogic, PortsAndRegistersCanComeAndGo) {
  auto now = kRegisters;
  now.inputs.push_back("d");
  now.outputs[1].second = "g3";
  now.cells.erase(now.cells.begin() + 3);  // r1: z reads the logic in front of it
  now.cells.back() = {"g3", "NOR2", {"g1", "d"}};
  const auto result = run(kRegisters, finished_registers(), now);
  ASSERT_TRUE(result.kept);
  EXPECT_EQ(result.kept->fresh, 1u) << "g3, which reads g1 now";
  EXPECT_EQ(result.cells.at("g0"), "NAND2_BIG");
  EXPECT_EQ(result.cells.at("g2"), "NOR2");
  EXPECT_FALSE(result.cells.contains("r1"));
}

// Two gates became one master with two outputs.
TEST(KeptLogic, EveryBitOfABusKeepsItsDriver) {
  // The cells in front of the bus are read by nothing else, the one of the highest bit too.
  auto mapped = kMapped, finished = kFinished;
  mapped.outputs.clear();
  mapped.buses = {
      {"y", {"g4", "g2", "g1"}}
  };
  finished.outputs.clear();
  finished.buses = {
      {"y", {"g4", "bs1_1", "g1"}}
  };
  const auto same = run(mapped, finished, mapped);
  ASSERT_TRUE(same.kept);
  EXPECT_EQ(same.kept->fresh, 0u);
  auto now = mapped;
  now.cells[3].type = "NAND2";
  const auto result = run(mapped, finished, now);
  ASSERT_TRUE(result.kept);
  EXPECT_EQ(result.kept->fresh, 1u);
  EXPECT_EQ(result.cells.at("g3"), "NAND2");
}

TEST(KeptLogic, AMasterWithTwoOutputsStaysWhole) {
  const Netlist mapped{
      {"a", "b", "c", "d"},
      {{"s", "g0"}, {"y", "g2"}},
      {{"g0", "XOR2", {"a", "b"}}, {"g1", "AND2", {"a", "b"}}, {"g2", "NAND2", {"g1", "c"}}}
  };
  Netlist finished{
      mapped.inputs, {{"s", "both"}, {"y", "g2"}}, {{"both", "HALF", {"a", "b"}}, {"g2", "NAND2_BIG", {"both'", "c"}}}
  };
  Library library, before;
  auto now = mapped;
  now.cells[2] = {"g2", "NOR2", {"g1", "d"}};
  const auto graph = build(library, "m", now), old = build(before, "m", mapped), done = build(before, "f", finished);
  for (const auto node : done->body().nodes()) {
    if (node.get_name() == "both") {
      node.get_driver_pin("Y").attr(attrs::mapped_net).set(std::string("g0"));
      node.get_driver_pin("C").attr(attrs::mapped_net).set(std::string("g1"));
    }
  }
  const auto wanted = behavior(*graph);
  const auto kept = keep_logic(library, *graph, *old, *done, Cell_functions(gates()));
  ASSERT_TRUE(kept);
  EXPECT_EQ(behavior(*graph), wanted);
  EXPECT_EQ(kept->kept, 1u);
  EXPECT_EQ(kept->fresh, 1u);
  EXPECT_EQ(cells_of(*graph).at("g2"), "NOR2");
  for (const auto node : graph->body().nodes()) {
    if (const auto io = node.get_subnode_io(); io && io->get_name() == "HALF") {
      EXPECT_EQ(synth::mapped_net_of(node.get_driver_pin("Y")), "g0");
      EXPECT_EQ(synth::mapped_net_of(node.get_driver_pin("C")), "g1");
      return;
    }
  }
  FAIL() << "the master is gone";
}

// Any netlist, any change of its form and any edit: the module computes what the mapper gave it.
TEST(KeptLogic, KeepsTheFunctionOfRandomEdits) {
  const std::vector<std::pair<std::string, unsigned>> types{{"INV", 1}, {"NAND2", 2}, {"NOR2", 2}, {"AND2", 2}, {"XOR2", 2}, {"AOI21", 3}, {"MUX2", 3}, {"NAND4", 4}};
#ifdef NDEBUG
  constexpr unsigned seeds = 300;
#else
  constexpr unsigned seeds = 60;  // debug containers are far slower
#endif
  size_t kept = 0, fresh = 0, runs = 0;
  for (unsigned seed = 0; seed < seeds; ++seed) {
    std::mt19937 random(seed);
    const auto below = [&](size_t n) { return static_cast<size_t>(random() % n); };
    Netlist mapped{{"a", "b", "c", "d", "e", "f", "g", "h"}, {}, {}};
    Names wires = mapped.inputs;
    const auto pick = [&](size_t n) {
      Names inputs;
      for (size_t i = 0; i < n; ++i) {
        const auto recent = std::min<size_t>(wires.size(), 14);
        inputs.push_back(wires[wires.size() - 1 - below(recent)]);
      }
      return inputs;
    };
    for (unsigned i = 0; i < 40; ++i) {
      const auto& [type, pins] = types[below(types.size())];
      mapped.cells.push_back({std::format("g{}", i), type, pick(pins)});
      wires.push_back(mapped.cells.back().name);
    }
    for (unsigned i = 0; i < 6; ++i) {
      mapped.outputs.emplace_back(std::format("y{}", i), wires[wires.size() - 1 - below(12)]);
    }
    // Other forms of single cells, and buffers.
    Netlist finished{mapped.inputs, mapped.outputs, {}};
    std::map<std::string, std::string> moved;
    unsigned id = 0;
    for (auto cell : mapped.cells) {
      for (auto& input : cell.inputs) {
        if (const auto at = moved.find(input); at != moved.end()) {
          input = at->second;
        }
      }
      const auto name = cell.name;
      const auto add = [&](const std::string& type, Names inputs, bool root = false) {
        finished.cells.push_back({std::format("bs{}_{}", seed, id++), type, std::move(inputs), root ? name : ""});
        return finished.cells.back().name;
      };
      const auto choice = below(4);
      if (cell.type == "NAND2" && choice == 0) {
        moved[name] = add("INV", {add("AND2", cell.inputs)}, true);
      } else if (cell.type == "AND2" && choice < 2) {
        moved[name] = add("NOR2", {add("INV", {cell.inputs[0]}), add("INV", {cell.inputs[1]})}, true);
      } else if (cell.type == "MUX2" && choice < 3) {
        const auto off = add("INV", {cell.inputs[2]});
        moved[name] = add("NAND2", {add("NAND2", {cell.inputs[1], cell.inputs[2]}), add("NAND2", {cell.inputs[0], off})}, true);
      } else if (cell.type == "NAND2") {
        finished.cells.push_back({name, "NAND2_BIG", cell.inputs});
        if (choice == 1) {
          moved[name] = add("BUF", {name});
        }
      } else {
        finished.cells.push_back(cell);
      }
    }
    for (auto& output : finished.outputs) {
      if (const auto at = moved.find(output.second); at != moved.end()) {
        output.second = at->second;
      }
    }
    // One or two cells change, or read something else.
    auto now = mapped;
    for (size_t edits = 1 + below(2); edits--;) {
      const auto at = below(now.cells.size());
      auto& cell = now.cells[at];
      if (below(2)) {
        cell.type = cell.inputs.size() == 2 ? "NOR2" : cell.inputs.size() == 3 ? "AOI21" : cell.type;
      } else {
        const auto before = now.inputs.size() + at;
        cell.inputs[below(cell.inputs.size())] = wires[below(before)];
      }
    }
    const auto result = run(mapped, finished, now);
    ASSERT_FALSE(HasFailure()) << "seed " << seed;
    if (result.kept) {
      ++runs;
      kept += result.kept->kept;
      fresh += result.kept->fresh;
    }
  }
  EXPECT_GT(runs, seeds - seeds / 15);
  EXPECT_GT(kept, 6 * fresh) << kept << " kept, " << fresh << " fresh";
}

}  // namespace
}  // namespace livehd::bsyn
