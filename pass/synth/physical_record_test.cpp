// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "physical_record.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <string>

#include "cell.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "physical_rc.hpp"
#include "timing_feedback.hpp"

namespace {
using livehd::synth::Physical_record;

Physical_record sample() {
  Physical_record record;
  record.timing = "fast-1";
  record.relations = {
      {1000, -12.5f},
      {2000,     40}
  };
  record.mapped("top__c1", "00ab", {4, 7, Physical_record::kNoRoot, 12});
  auto& region = record.regions["top__c1"];
  region.stage = "final";
  region.occurrences = 2;
  region.wire_ff = 0.375f;
  region.roots = {
      { 4, 1.5f, 2.25f, 3.5f, 20,                                 -12.5f, 1000,  7.75f},
      { 7,    4,     5,    1, 10, std::numeric_limits<float>::infinity(),    0,      0},
      {12,    6,     7,    2, 15,                                     30, 2000, 1.125f}
  };
  region.ports = {
      {"a[0]",                {0.5f, 9}},
      {   "y", {3, 4, 1800, -200, 2000}}
  };
  region.state = {
      {"acc[3]", {2.5f, 31, 44}}
  };
  return record;
}

std::string scratch(const char* name) {
  const auto directory = std::string(std::getenv("TEST_TMPDIR")) + "/" + name;
  std::filesystem::remove_all(directory);
  return directory;
}
}  // namespace

TEST(PhysicalRecord, TheShardReadsBackAsWritten) {
  const auto record = sample();
  EXPECT_EQ(Physical_record::parse(record.text()), record);
  const auto directory = scratch("physical_record");
  EXPECT_EQ(Physical_record::load(directory), Physical_record{});  // no shard: an empty record
  record.save(directory);
  EXPECT_EQ(Physical_record::load(directory), record);
  EXPECT_EQ(Physical_record::load(directory).text(), record.text());
}

TEST(PhysicalRecord, ARootIsFoundByStructureAndLiteral) {
  const auto record = sample();
  const auto* root = record.find("top__c1", "00ab", 12);
  ASSERT_NE(root, nullptr);
  EXPECT_FLOAT_EQ(root->x_um, 6);
  EXPECT_FLOAT_EQ(root->slack_ps, 30);
  EXPECT_FLOAT_EQ(root->period_ps, 2000);
  EXPECT_EQ(record.find("top__c1", "00ab", 5), nullptr);   // not a root of the cover
  EXPECT_EQ(record.find("top__c1", "ffff", 12), nullptr);  // other logic
  EXPECT_EQ(record.find("top__c2", "00ab", 12), nullptr);  // other region
  EXPECT_FALSE(std::isfinite(record.find("top__c1", "00ab", 7)->slack_ps));
}

TEST(PhysicalRecord, AMappingKeepsWhatWasMeasuredOnTheSameLogic) {
  auto record = sample();
  // The same logic mapped again with other cells: the roots are named by literal and stay.
  record.mapped("top__c1", "00ab", {4, 12});
  EXPECT_EQ(record.regions["top__c1"].roots.size(), 3u);
  EXPECT_EQ(record.regions["top__c1"].cover.size(), 2u);
  EXPECT_EQ(record.regions["top__c1"].ports.size(), 2u);
  // Another structure of the module: its literals name other nodes, so the roots go. The ports of the module and
  // the mean wire of the region stay.
  record.mapped("top__c1", "00ac", {4});
  EXPECT_TRUE(record.regions["top__c1"].roots.empty());
  EXPECT_EQ(record.regions["top__c1"].ports.size(), 2u);
  EXPECT_EQ(record.regions["top__c1"].state.size(), 1u);
  EXPECT_FLOAT_EQ(record.regions["top__c1"].wire_ff, 0.375f);
  EXPECT_EQ(record.find("top__c1", "00ab", 4), nullptr);
  EXPECT_EQ(record.find("top__c1", "00ac", 4), nullptr);
}

TEST(PhysicalRecord, TextThatIsNotARecordIsRefused) {
  EXPECT_THROW((void)Physical_record::parse("{}"), std::runtime_error);
  EXPECT_THROW((void)Physical_record::parse("not json"), std::runtime_error);
  auto text = sample().text();
  text.replace(text.find("\"schema\":1"), 10, "\"schema\":2");
  EXPECT_THROW((void)Physical_record::parse(text), std::runtime_error);
  const auto directory = scratch("physical_record_bad");
  std::filesystem::create_directories(directory);
  std::ofstream(Physical_record::path(directory)) << "{\"schema\":1}";
  EXPECT_THROW((void)Physical_record::load(directory), std::runtime_error);
}

namespace {
// Two instances of one region (u0, u1), each an inverter g0 into a NAND g1 on the output y, with an unnamed register
// g1_DFF beside them; a buffer the placement added; the region input a comes from the terminal `a`.
struct Placed {
  livehd::physical::Parasitics rc;
  livehd::timing::Feedback fb;
  livehd::synth::Physical_sample sample;
  Placed() {
    fb.time_unit_ps = 1000;  // the timer speaks ns
    fb.clock_period = 2;
    int64_t x = 0;
    for (const auto* prefix : {"u0.", "u1."}) {
      const std::string p = prefix;
      for (const auto* cell : {"g0_INV", "g1_NAND2", "g1_DFF", "__place_rebuffer_g0_INV_0"}) {
        rc.cells.push_back({p + cell, x += 1000, 2 * x, 0, "M", 100, 100});
      }
      net(p + "g0_INV:Y", {p + "g1_NAND2:A"}, 3);
      net(p + "g1_NAND2:Y", {p + "g1_DFF:D"}, 5);
      net(p + "g1_DFF:Q", {p + "g1_NAND2:B"}, 7);
      net(p + "__place_rebuffer_g0_INV_0:Y", {p + "g0_INV:A"}, 11);
      const bool late = p == "u1.";
      pin(p + "g0_INV:Y", late ? -0.25 : 0.5, 0.02, 1.5);
      pin(p + "g1_NAND2:Y", late ? -0.125 : 0.75, 0.04, 2.5);
      pin(p + "g1_DFF:Q", 1.0, 0.03, 1.0);
      // The boundary: y is required at the NAND, a arrives at the pin it enters by.
      fb.pin(p + "g1_NAND2:Y").required = late ? 1.5 : 1.9;
      fb.pin(p + "__place_rebuffer_g0_INV_0:A").arrival = 0.3;
      fb.pin(p + "__place_rebuffer_g0_INV_0:A").slack = late ? 0.1 : 0.6;
      fb.pin(p + "g1_DFF:CLK").clock = true;
    }
    net("a", {"u0.__place_rebuffer_g0_INV_0:A", "u1.__place_rebuffer_g0_INV_0:A"}, 20);
    net("clk", {"u0.g1_DFF:CLK", "u1.g1_DFF:CLK"}, 30);
    rc.terminals.push_back({"a", 500, 250});
    fb.pin("slow:D").slack = 3.0;  // a second relation
    fb.pin("slow:D").period = 8;
    sample.stage = "final";
    sample.timing = "fast";
    sample.dbu_per_um = 1000;
    sample.parasitics = &rc;
    sample.timing_pins = &fb;
    // By the hierarchy of the mapped design: the buffer the placement added is no cell of the region.
    sample.region_of = [](std::string_view instance) -> livehd::synth::Physical_sample::Owner {
      if ((instance.starts_with("u0.") || instance.starts_with("u1.")) && instance.find("__place_") == std::string_view::npos) {
        return {"top__c1", instance.substr(3)};
      }
      return {};
    };
    sample.ports["top__c1"] = {
        {   "y",  true,                  "g1_NAND2",  ""},
        {   "a", false, "__place_rebuffer_g0_INV_0", "A"},
        {"gone",  true,                      "g9_X",  ""}
    };
  }
  void net(const std::string& driver, std::initializer_list<std::string> sinks, double length) {
    livehd::physical::Rc_net n;
    n.driver = driver;
    n.nodes.push_back({driver, 0.25});  // the wire: a quarter fF at every pin
    for (const auto& sink : sinks) {
      n.nodes.push_back({sink, 0.25});
    }
    n.wire_length_um = length;
    rc.nets.push_back(std::move(n));
  }
  void pin(const std::string& label, double slack, double slew, double load) {
    auto& p = fb.pin(label);
    p.slack = slack;
    p.slew = slew;
    p.load_ff = load;
  }
};
}  // namespace

TEST(PhysicalRecord, MorePinsOnPlacedCellsDoNotRepeatHierarchyLookups) {
  Placed placed;
  Physical_record record;
  record.mapped("top__c1", "00ab", {6, 9});
  size_t lookups = 0;
  const auto owner = placed.sample.region_of;
  placed.sample.region_of = [&](std::string_view name) {
    ++lookups;
    return owner(name);
  };
  ASSERT_EQ(record.measure(placed.sample).ports, 2u);
  const auto baseline = lookups;
  lookups = 0;
  placed.net("select", {"u0.g1_DFF:EN", "u1.g1_DFF:EN"}, 10);
  EXPECT_EQ(record.measure(placed.sample).ports, 2u);
  EXPECT_EQ(lookups, baseline);
}

TEST(PhysicalRecord, PairedOutputsKeepSeparateDeadlinesWithoutACutCover) {
  Placed placed;
  Physical_record record;
  record.mapped("top__c1", "ware/paired-add", {});
  placed.net("u1.g1_NAND2:CO", {"carry:D"}, 12);
  placed.pin("u1.g1_NAND2:CO", -0.3, 0.2, 0.1);
  placed.fb.pin("u1.g1_NAND2:CO").required = 1.25;
  placed.sample.ports["top__c1"] = {
      {  "sum", true, "g1_NAND2",  "Y"},
      {"carry", true, "g1_NAND2", "CO"}
  };
  const auto harvest = record.measure(placed.sample);
  EXPECT_EQ(harvest.roots, 0u);
  ASSERT_EQ(harvest.ports, 2u);
  const auto& region = record.regions.at("top__c1");
  EXPECT_FLOAT_EQ(region.ports.at("sum").time_ps, 1500);
  EXPECT_FLOAT_EQ(region.ports.at("carry").time_ps, 1250);
}

TEST(PhysicalRecord, APlacementIsMeasuredAtTheRootsOfTheCover) {
  Placed placed;
  Physical_record record;
  record.mapped("top__c1", "00ab", {6, 9});  // g0 realizes literal 6, g1 literal 9
  record.mapped("top__c2", "00cd", {2});     // not in this placement
  const auto harvest = record.measure(placed.sample);
  EXPECT_EQ(harvest.regions, 1u);
  EXPECT_EQ(harvest.occurrences, 2u);
  EXPECT_EQ(harvest.roots, 2u);
  EXPECT_EQ(harvest.ports, 2u);
  const auto& region = record.regions["top__c1"];
  EXPECT_EQ(region.stage, "final");
  EXPECT_EQ(region.occurrences, 2u);
  ASSERT_EQ(region.roots.size(), 2u);  // the register g1_DFF and the added buffer are no roots
  // The register is kept by its name, with the wire it drives: g1 is the NAND for the cover and the DFF here.
  EXPECT_EQ(harvest.state, 1u);
  ASSERT_EQ(region.state.size(), 1u);
  EXPECT_FLOAT_EQ(region.state.at("g1_DFF")[0], 0.5f);
  EXPECT_FLOAT_EQ(region.state.at("g1_DFF")[1], 7);
  EXPECT_FLOAT_EQ(region.state.at("g1_DFF")[2], 7);  // no buffer behind it: the tree is the net
  // u1 has the least slack: its cells are the record.
  const auto* inverter = record.find("top__c1", "00ab", 6);
  const auto* nand = record.find("top__c1", "00ab", 9);
  ASSERT_NE(inverter, nullptr);
  ASSERT_NE(nand, nullptr);
  EXPECT_FLOAT_EQ(inverter->x_um, 5);
  EXPECT_FLOAT_EQ(inverter->y_um, 10);
  EXPECT_FLOAT_EQ(inverter->slack_ps, -250);
  EXPECT_FLOAT_EQ(inverter->slew_ps, 20);
  EXPECT_FLOAT_EQ(inverter->load_ff, 1.5f);
  EXPECT_FLOAT_EQ(inverter->period_ps, 2000);
  EXPECT_FLOAT_EQ(inverter->net_um, 3);
  EXPECT_FLOAT_EQ(inverter->wire_ff, 0.5f);
  EXPECT_FLOAT_EQ(nand->x_um, 6);
  EXPECT_FLOAT_EQ(nand->slack_ps, -125);
  EXPECT_FLOAT_EQ(nand->net_um, 5);
  // The mean wire of the roots stands for a cell of the region that has no measured root.
  const auto& measured_region = record.regions.find("top__c1")->second;
  double total_wire = 0;
  for (const auto& root : measured_region.roots) {
    total_wire += root.wire_ff;
  }
  EXPECT_GT(measured_region.wire_ff, 0);
  EXPECT_FLOAT_EQ(measured_region.wire_ff, static_cast<float>(total_wire / static_cast<double>(measured_region.roots.size())));
  // The output port is where its cell is, the input port where the terminal that drives it is.
  ASSERT_EQ(region.ports.size(), 2u);
  EXPECT_FLOAT_EQ(region.ports.at("y").x_um, 6);
  EXPECT_FLOAT_EQ(region.ports.at("a").x_um, 0.5f);
  EXPECT_FLOAT_EQ(region.ports.at("a").y_um, 0.25f);
  // And each keeps the boundary time of the kept instance: when y is required, when a arrives.
  EXPECT_FLOAT_EQ(region.ports.at("y").time_ps, 1500);
  EXPECT_FLOAT_EQ(region.ports.at("y").slack_ps, -125);
  EXPECT_FLOAT_EQ(region.ports.at("y").period_ps, 2000);
  EXPECT_FLOAT_EQ(region.ports.at("a").time_ps, 300);
  EXPECT_FLOAT_EQ(region.ports.at("a").slack_ps, 100);
  EXPECT_FLOAT_EQ(record.score(region.ports.at("y").slack_ps, region.ports.at("y").period_ps, 10), record.score(*nand, 10));
  EXPECT_LT(record.score(region.ports.at("a").slack_ps, region.ports.at("a").period_ps, 10), 0);  // outside the window
  // One row per timing relation, with its least slack.
  ASSERT_EQ(record.relations.size(), 2u);
  EXPECT_FLOAT_EQ(record.relations[0].period_ps, 2000);
  EXPECT_FLOAT_EQ(record.relations[0].worst_slack_ps, -250);
  EXPECT_FLOAT_EQ(record.relations[1].period_ps, 8000);
  EXPECT_FLOAT_EQ(record.relations[1].worst_slack_ps, 3000);
  EXPECT_TRUE(record.regions["top__c2"].roots.empty());
  EXPECT_EQ(Physical_record::parse(record.text()), record);
}

TEST(PhysicalRecord, TheBuffersThePlacementAddedAreWireOfTheNetTheySplit) {
  Placed placed;
  // u1's NAND reaches its register through an added buffer, and its inverter also feeds a two-input cell that is no
  // cell of the region.
  const auto label = [](const std::string& text) {
    livehd::Pin_label pin;
    pin = text;
    return pin;
  };
  for (auto& net : placed.rc.nets) {
    if (net.driver == label("u1.g1_NAND2:Y")) {
      net.nodes.back().pin = label("u1.__place_rebuffer_n_0:A");
    }
  }
  placed.rc.cells.push_back({"u1.__place_rebuffer_n_0", 9000, 9000, 0, "M", 100, 100});
  placed.rc.cells.push_back({"glue", 9000, 9000, 0, "M", 100, 100});
  placed.net("u1.__place_rebuffer_n_0:Y", {"u1.g1_DFF:D"}, 13);
  placed.net("glue:Y", {"far:D"}, 100);
  for (auto& net : placed.rc.nets) {
    if (net.driver == label("u1.g0_INV:Y")) {
      net.nodes.push_back({std::string("glue:A"), 0.25});
      net.nodes.push_back({std::string("glue:B"), 0.25});
    }
  }
  Physical_record record;
  record.mapped("top__c1", "00ab", {6, 9});
  (void)record.measure(placed.sample);
  const auto* inverter = record.find("top__c1", "00ab", 6);
  const auto* nand = record.find("top__c1", "00ab", 9);
  ASSERT_NE(inverter, nullptr);
  ASSERT_NE(nand, nullptr);
  EXPECT_FLOAT_EQ(nand->net_um, 5);  // what its output pin sees: the net to the buffer
  EXPECT_FLOAT_EQ(nand->wire_ff, 0.5f);
  EXPECT_FLOAT_EQ(nand->tree_um, 5 + 13);  // down to the register: with the net of the buffer
  EXPECT_FLOAT_EQ(inverter->net_um, 3);
  EXPECT_FLOAT_EQ(inverter->tree_um, 3);  // the two-input cell is logic, not a buffer on this net
  EXPECT_FLOAT_EQ(inverter->wire_ff, 1.0f);
}

TEST(PhysicalRecord, SlacksOfAnotherTimingModelAreDropped) {
  Placed placed;
  Physical_record record;
  record.mapped("top__c1", "00ab", {6, 9});
  record.mapped("top__c2", "00cd", {2});
  record.timing = "other";
  record.regions["top__c2"].roots = {
      {2, 1, 1, 1, 1, -5, 1000, 1}
  };
  record.regions["top__c2"].stage = "final";
  (void)record.measure(placed.sample);
  EXPECT_EQ(record.timing, "fast");
  EXPECT_TRUE(record.regions["top__c2"].roots.empty());
  EXPECT_TRUE(record.regions["top__c2"].stage.empty());
  EXPECT_EQ(record.regions["top__c2"].cover.size(), 1u);  // the cover is the mapping's, not the timer's
  EXPECT_EQ(record.regions["top__c1"].roots.size(), 2u);
}

TEST(PhysicalRecord, ThePortBitsOfAMappedBodyAreFoundThroughItsBusPlumbing) {
  namespace gu = livehd::graph_util;
  hhds::GraphLibrary library;
  const auto declare = [&](const char* name, std::initializer_list<const char*> inputs) {
    auto io = library.create_io(name);
    hhds::Port_id port = 1;
    for (const auto* input : inputs) {
      io->add_input(input, port++);
    }
    io->add_output("Y", port);
    return io;
  };
  const auto inv = declare("INV", {"A"}), nand = declare("NAND2", {"A", "B"});
  auto top = library.create_io("top__c1");
  top->add_input("en", 1);
  top->add_input("a", 2);
  top->set_bits("a", 4);
  top->add_output("y", 3);
  top->add_output("o", 4);
  top->set_bits("o", 2);
  auto g = top->create_graph();
  const auto cell = [&](const std::shared_ptr<hhds::GraphIO>& io, const char* name) {
    auto node = gu::create_typed_node(*g, Ntype_op::Sub);
    node.set_subnode(io);
    node.attr(hhds::attrs::name).set(name);
    return node;
  };
  const auto bus = g->get_input_pin("a");
  gu::set_bits(bus, 4);
  const auto bit = [&](int b) {
    auto pin = gu::create_get_mask(*g, bus, b).create_driver_pin(0);
    gu::set_ubits(pin, 1);
    return pin;
  };
  const auto g0 = cell(inv, "g0_INV"), g1 = cell(nand, "g1_NAND2"), g2 = cell(inv, "g2_INV");
  g->get_input_pin("en").connect_sink(g0.create_sink_pin("A"));
  g0.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  bit(2).connect_sink(g1.create_sink_pin("A"));
  bit(0).connect_sink(g1.create_sink_pin("B"));
  const auto high = g1.create_driver_pin("Y");
  high.connect_sink(g2.create_sink_pin("A"));
  const auto low = g2.create_driver_pin("Y");
  // o = {g1, g2}: lane 0 of the Concat is the most significant bit.
  auto concat = gu::create_typed_node(*g, Ntype_op::Concat);
  const auto one = gu::create_const(*g, *Dlop::create_integer(1));
  one.connect_sink(gu::setup_sink_pid(concat, 3));
  low.connect_sink(concat.create_sink_pin(2));
  one.connect_sink(gu::setup_sink_pid(concat, 1));
  high.connect_sink(concat.create_sink_pin(0));
  auto word = concat.create_driver_pin(0);
  gu::set_bits(word, 2);
  word.connect_sink(g->get_output_pin("o"));

  std::map<std::string, std::string> found;
  for (const auto& port : livehd::synth::region_ports(*g)) {
    found[port.name] = std::string(port.output ? "out " : "in ") + port.cell + (port.pin.empty() ? "" : ":" + port.pin);
  }
  const std::map<std::string, std::string> expected{
      {   "y",    "out g0_INV"},
      {"o[1]",  "out g1_NAND2"},
      {"o[0]",    "out g2_INV"},
      {  "en",   "in g0_INV:A"},
      {"a[2]", "in g1_NAND2:A"},
      {"a[0]", "in g1_NAND2:B"},
  };
  EXPECT_EQ(found, expected);
}

// Such an output has no cell that tells when it is ready or needed.
TEST(PhysicalRecord, AnOutputBitWithoutACellIsABitOfAnInput) {
  namespace gu = livehd::graph_util;
  hhds::GraphLibrary library;
  auto inv = library.create_io("INV");
  inv->add_input("A", 1);
  inv->add_output("Y", 2);
  auto top = library.create_io("top__c1");
  top->add_input("en", 1);
  top->add_input("a", 2);
  top->set_bits("a", 4);
  top->add_output("y", 3);
  top->add_output("o", 4);
  top->set_bits("o", 2);
  auto g = top->create_graph();
  const auto bus = g->get_input_pin("a");
  gu::set_bits(bus, 4);
  const auto bit = [&](int b) {
    auto pin = gu::create_get_mask(*g, bus, b).create_driver_pin(0);
    gu::set_ubits(pin, 1);
    return pin;
  };
  auto g0 = gu::create_typed_node(*g, Ntype_op::Sub);
  g0.set_subnode(inv);
  bit(0).connect_sink(g0.create_sink_pin("A"));
  g->get_input_pin("en").connect_sink(g->get_output_pin("y"));
  // o = {a[2], g0}: lane 0 of the Concat is the most significant bit.
  auto concat = gu::create_typed_node(*g, Ntype_op::Concat);
  const auto one = gu::create_const(*g, *Dlop::create_integer(1));
  one.connect_sink(gu::setup_sink_pid(concat, 3));
  g0.create_driver_pin("Y").connect_sink(concat.create_sink_pin(2));
  one.connect_sink(gu::setup_sink_pid(concat, 1));
  bit(2).connect_sink(concat.create_sink_pin(0));
  auto word = concat.create_driver_pin(0);
  gu::set_bits(word, 2);
  word.connect_sink(g->get_output_pin("o"));

  auto passed = livehd::synth::passed_bits(*g);
  std::ranges::sort(passed);
  EXPECT_EQ(passed, (std::vector<std::pair<std::string, std::string>>{
                        {"o[1]", "a[2]"},
                        {   "y",   "en"}
  }));
}

TEST(PhysicalRecord, CriticalityIsDerivedFromTheRawSlackAtEveryUse) {
  Physical_record record;
  record.relations = {
      {1000, -50},
      {4000,  20}
  };
  const auto at = [](float slack, float period) {
    Physical_record::Root root;
    root.slack_ps = slack;
    root.period_ps = period;
    return root;
  };
  // A 1 ns relation that misses by 50 ps, 10% window: the limit is 1000 - 0.9 * 1050 = +55 ps.
  EXPECT_FLOAT_EQ(record.score(at(-50, 1000), 10), 1.0F);
  EXPECT_FLOAT_EQ(record.score(at(-25, 1000), 10), 0.75F);
  EXPECT_FLOAT_EQ(record.score(at(0, 1000), 10), 0.5F);
  EXPECT_FLOAT_EQ(record.score(at(27.5F, 1000), 10), 0.25F);
  EXPECT_LT(record.score(at(60, 1000), 10), 0);
  // The same record under another window: nothing was baked.
  EXPECT_GE(record.score(at(60, 1000), 20), 0);    // limit 1000 - 0.8 * 1050 = +160 ps
  EXPECT_LT(record.score(at(27.5F, 1000), 0), 0);  // limit 1000 - 1050 = -50 ps: only the worst path
  // A relation that meets its budget has a guardband only: limit 4000 - 0.9 * 4000 = +400 ps.
  EXPECT_FLOAT_EQ(record.score(at(100, 4000), 10), 0.375F);
  EXPECT_LT(record.score(at(500, 4000), 10), 0);
  EXPECT_LT(record.score(at(std::numeric_limits<float>::infinity(), 1000), 10), 0);  // no timed path
  EXPECT_LT(Physical_record{}.score(at(-50, 1000), 10), 0);                          // no relation recorded
}
