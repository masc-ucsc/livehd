// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "design_fanout.hpp"

#include <format>
#include <memory>
#include <string>

#include "cell.hpp"
#include "cell_netlist.hpp"
#include "gtest/gtest.h"
#include "hhds/attrs/name.hpp"
#include "hhds/graph.hpp"
#include "node_util.hpp"
#include "test_library.hpp"

namespace {
using namespace livehd;
namespace gu = livehd::graph_util;

// The sized test library (INVx1/x2/x4, BUFx1, NAND2) over a mapped hierarchy: one region drives a net that other
// regions read.
struct Design {
  hhds::GraphLibrary          library;
  tmap::Match_library         cells = tmap::test::timed_library_of(tmap::test::sized_library());
  timing::fast::Report_inputs inputs;

  Design() {
    inputs.liberty_text = tmap::test::sized_library();
    inputs.sdc_text     = "create_clock -name v -period 1000\n";
    inputs.io_load_ff   = 1;
    inputs.time_unit_ps = 1;
  }
  auto cell(hhds::Graph& g, const std::string& type, const std::string& name) {
    for (uint32_t id = 0; id < cells.size(); ++id) {
      if (cells.gate(id).name == type) {
        auto node = gu::create_typed_node(g, Ntype_op::Sub);
        node.set_subnode(synth::declare_cell(library, cells.cells().type(id)).io);
        node.attr(hhds::attrs::name).set(name);
        return node;
      }
    }
    throw std::runtime_error("no cell " + type);
  }
  // A region reading `a` with `loads` inverters, one output each.
  std::shared_ptr<hhds::GraphIO> reader(const std::string& name, int loads) {
    auto io = library.create_io(name);
    io->add_input("a", 1);
    for (int i = 0; i < loads; ++i) {
      io->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
    }
    auto g = io->create_graph();
    for (int i = 0; i < loads; ++i) {
      const auto u = cell(*g, "INVx1", std::format("g{}_INVx1", i));
      g->get_input_pin("a").connect_sink(u.create_sink_pin("A"));
      u.create_driver_pin("Y").connect_sink(g->get_output_pin(std::format("y{}", i)));
    }
    return io;
  }
  // top: a -> [driver region: one inverter] -> `copies` instances of `region`; every reader output is a top output.
  // With `driven` false the readers take the top input itself.
  std::shared_ptr<hhds::Graph> top(const std::shared_ptr<hhds::GraphIO>& region, int loads, int copies, bool driven = true) {
    auto dio = library.create_io("driver");
    dio->add_input("a", 1);
    dio->add_output("y", 2);
    auto dg = dio->create_graph();
    const auto inv = cell(*dg, "INVx1", "g0_INVx1");
    dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
    inv.create_driver_pin("Y").connect_sink(dg->get_output_pin("y"));

    auto io = library.create_io("top");
    io->add_input("a", 1);
    hhds::Port_id port = 2;
    for (int c = 0; c < copies; ++c) {
      for (int i = 0; i < loads; ++i) {
        io->add_output(std::format("y{}_{}", c, i), port++);
      }
    }
    auto g = io->create_graph();
    auto source = g->get_input_pin("a");
    if (driven) {
      auto d = gu::create_typed_node(*g, Ntype_op::Sub);
      d.set_subnode(dio);
      d.attr(hhds::attrs::name).set("d");
      source.connect_sink(d.create_sink_pin("a"));
      source = d.create_driver_pin("y");
    }
    for (int c = 0; c < copies; ++c) {
      auto r = gu::create_typed_node(*g, Ntype_op::Sub);
      r.set_subnode(region);
      r.attr(hhds::attrs::name).set(std::format("r{}", c));
      source.connect_sink(r.create_sink_pin("a"));
      for (int i = 0; i < loads; ++i) {
        r.create_driver_pin(std::format("y{}", i)).connect_sink(g->get_output_pin(std::format("y{}_{}", c, i)));
      }
    }
    return g;
  }
  static int buffers(hhds::Graph& g) {
    int count = 0;
    for (auto node : g.body().nodes()) {
      count += node.get_name().starts_with("xf") ? 1 : 0;
    }
    return count;
  }
  // The widest net of a region, in pins of its own cells.
  static size_t widest(hhds::Graph& g) {
    size_t most = 0;
    for (auto node : g.body().nodes()) {
      for (const auto& pin : node.out_pins()) {
        size_t count = 0;
        for ([[maybe_unused]] const auto& edge : pin.out_edges()) {
          ++count;
        }
        most = std::max(most, count);
      }
    }
    return most;
  }
};

TEST(DesignFanout, ANetUnderTheCapIsUntouched) {
  Design d;
  const auto region = d.reader("reader", 2);
  d.top(region, 2, 2);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 0u);
  EXPECT_EQ(stats.buffers, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 0);
}

TEST(DesignFanout, AWeakDriverUnderTheCapGetsEntryBuffers) {
  // 3 regions x 5 loads on the smallest inverter, under a cap of 16. The region of the loads does not see the driver;
  // the design does: 15 pins cost the inverter more than a buffer in front of each five.
  Design d;
  const auto region = d.reader("reader", 5);
  d.top(region, 5, 3);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16);
  EXPECT_EQ(stats.nets, 0u);
  EXPECT_EQ(stats.weak, 1u);
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.buffers, 1u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);
  // The driver now carries three buffers: nothing is left to gain.
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 16);
  EXPECT_EQ(again.weak, 0u);
  EXPECT_EQ(again.buffers, 0u);
}

TEST(DesignFanout, EachRegionEntryOfAWideNetGetsOneBuffer) {
  // 3 regions x 3 loads = 9 loads on one inverter, never more than 3 in a region. The region is one definition: one
  // buffer serves its three occurrences, and the driver sees three pins.
  Design d;
  const auto region = d.reader("reader", 3);
  d.top(region, 3, 3);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.buffers, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);
  // Nothing is left to do.
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.nets, 0u);
  EXPECT_EQ(again.buffers, 0u);
}

TEST(DesignFanout, AnEntryPastTheCapGetsATree) {
  // 2 regions x 5 loads against a cap of 2: no net of a region's own cells is left with more than 2 loads.
  Design d;
  const auto region = d.reader("reader", 5);
  d.top(region, 5, 2);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 2);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.entries, 1u);
  EXPECT_EQ(stats.buffers, 4u);  // the entry, two branches, and one more under the branch of three
  EXPECT_LE(Design::widest(*region->get_graph()), 2u);
}

TEST(DesignFanout, ADeepTreeIsInverterPairsAndEveryLoadKeepsItsPolarity) {
  // The test library's inverter is half its buffer: two tree levels are a pair of inverter levels. Every load must
  // still sit behind an even number of them, whatever the count leaves over.
  for (const int loads : {5, 6, 7, 9, 13}) {
    Design d;
    const auto region = d.reader("reader", loads);
    d.top(region, loads, 2);
    const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 2);
    EXPECT_EQ(stats.entries, 1u) << loads;
    EXPECT_GT(stats.inverters, 0u) << loads;
    EXPECT_LE(Design::widest(*region->get_graph()), 2u) << loads;
    auto& g = *region->get_graph();
    int found = 0;
    for (auto node : g.body().nodes()) {
      if (!node.get_name().starts_with("g")) {
        continue;  // a tree cell
      }
      ++found;
      bool odd = false;
      auto from = node.get_sink_pin("A").get_driver_pin();
      for (int steps = 0; from.get_master_node().get_name().starts_with("xf"); ++steps) {
        ASSERT_LT(steps, 16) << loads;
        const auto via = from.get_master_node();
        odd ^= via.get_name().find("_INV") != std::string_view::npos;
        from = via.get_sink_pin("A").get_driver_pin();
      }
      EXPECT_FALSE(odd) << loads << " loads: " << node.get_name() << " reads the complement";
    }
    EXPECT_EQ(found, loads);
  }
}

TEST(DesignFanout, MoreRegionsThanTheCapGetATreeWhereTheParentDealsThemOut) {
  // The driver's region has one use, its output port; the parent wires that port to five region instances. Past the
  // cap of 4 the tree goes into the parent, on the instance output, under the entry buffer each region keeps.
  Design d;
  const auto region = d.reader("reader", 2);
  const auto top = d.top(region, 2, 5);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.drivers, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);  // the entry buffer each reader occurrence shares
  EXPECT_EQ(Design::buffers(*top), 2);
  EXPECT_LE(Design::widest(*top), 4u);
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.drivers, 0u);
  EXPECT_EQ(again.over, 0u);
}

TEST(DesignFanout, ANetRepeatedOnManyPortsGetsATreeInTheDriversRegion) {
  // The driver's region repeats the net on 12 output ports, one per reader region of 2 loads: past the cap of 4 the
  // driver would see 12 entry pins. The ports are uses in the driver's region, so the tree goes there.
  Design d;
  const auto region = d.reader("reader", 2);
  constexpr int ports = 12;
  auto dio = d.library.create_io("fan");
  dio->add_input("a", 1);
  for (int i = 0; i < ports; ++i) {
    dio->add_output(std::format("y{}", i), static_cast<hhds::Port_id>(i + 2));
  }
  auto dg = dio->create_graph();
  const auto inv = d.cell(*dg, "INVx1", "g0_INVx1");
  dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  for (int i = 0; i < ports; ++i) {
    inv.create_driver_pin("Y").connect_sink(dg->get_output_pin(std::format("y{}", i)));
  }
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  hhds::Port_id port = 2;
  for (int c = 0; c < ports; ++c) {
    for (int i = 0; i < 2; ++i) {
      io->add_output(std::format("y{}_{}", c, i), port++);
    }
  }
  auto g = io->create_graph();
  auto f = gu::create_typed_node(*g, Ntype_op::Sub);
  f.set_subnode(dio);
  f.attr(hhds::attrs::name).set("f");
  g->get_input_pin("a").connect_sink(f.create_sink_pin("a"));
  for (int c = 0; c < ports; ++c) {
    auto r = gu::create_typed_node(*g, Ntype_op::Sub);
    r.set_subnode(region);
    r.attr(hhds::attrs::name).set(std::format("r{}", c));
    f.create_driver_pin(std::format("y{}", c)).connect_sink(r.create_sink_pin("a"));
    for (int i = 0; i < 2; ++i) {
      r.create_driver_pin(std::format("y{}", i)).connect_sink(g->get_output_pin(std::format("y{}_{}", c, i)));
    }
  }
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.drivers, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*region->get_graph()), 1);  // the entry buffer each reader occurrence shares
  EXPECT_GE(Design::buffers(*dg), 3);
  EXPECT_LE(Design::widest(*dg), 4u);
  // Every port is still driven, through buffers only, from the inverter.
  for (int i = 0; i < ports; ++i) {
    auto from = dg->get_output_pin(std::format("y{}", i)).get_driver_pin();
    for (int steps = 0; from.get_master_node().get_name().starts_with("xf"); ++steps) {
      ASSERT_LT(steps, 8);
      EXPECT_EQ(from.get_master_node().get_name().find("_INV"), std::string_view::npos);
      from = from.get_master_node().get_sink_pin("A").get_driver_pin();
    }
    EXPECT_EQ(from.get_master_node().get_name(), "g0_INVx1") << i;
  }
  // The next pass finds nothing over the cap.
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.drivers, 0u);
  EXPECT_EQ(again.over, 0u);
}

// A region reading bit 0 of a two-bit input `a` with one inverter.
std::shared_ptr<hhds::GraphIO> bus_reader(Design& d) {
  auto io = d.library.create_io("bus_reader");
  io->add_input("a", 1);
  io->set_bits("a", 2);
  io->add_output("y", 2);
  auto g = io->create_graph();
  auto take = gu::create_get_mask(*g, g->get_input_pin("a"), 0);
  auto bit = take.create_driver_pin(0);
  gu::set_ubits(bit, 1);
  const auto u = d.cell(*g, "INVx1", "g0_INVx1");
  bit.connect_sink(u.create_sink_pin("A"));
  u.create_driver_pin("Y").connect_sink(g->get_output_pin("y"));
  return io;
}
// Top outputs y<c> of `copies` bus readers that read `bus`.
void read_bus(hhds::Graph& g, const std::shared_ptr<hhds::GraphIO>& reader, const hhds::Pin_class& bus, int copies) {
  for (int c = 0; c < copies; ++c) {
    auto r = gu::create_typed_node(g, Ntype_op::Sub);
    r.set_subnode(reader);
    r.attr(hhds::attrs::name).set(std::format("r{}", c));
    bus.connect_sink(r.create_sink_pin("a"));
    r.create_driver_pin("y").connect_sink(g.get_output_pin(std::format("y{}", c)));
  }
}
// Each bus reader instance of `g`, by the driver of its input.
std::vector<hhds::Pin_class> reader_inputs(hhds::Graph& g) {
  std::vector<hhds::Pin_class> found;
  for (auto node : g.body().nodes()) {
    if (node.get_name().starts_with("r")) {
      found.push_back(node.get_sink_pin("a").get_driver_pin());
    }
  }
  return found;
}

TEST(DesignFanout, AConcatReadByMoreInstancesThanTheCapIsCopied) {
  // The driver's bit is lane 0 of a two-bit concat (the other lane a top input) that 6 bus readers read: past the cap
  // of 4 the concat is copied, each copy feeding a group of readers within the cap, all reading the same lanes.
  Design d;
  const auto reader = bus_reader(d);
  auto dio = d.library.create_io("driver");
  dio->add_input("a", 1);
  dio->add_output("y", 2);
  auto dg = dio->create_graph();
  const auto inv = d.cell(*dg, "INVx1", "g0_INVx1");
  dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
  inv.create_driver_pin("Y").connect_sink(dg->get_output_pin("y"));
  constexpr int copies = 6;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  io->add_input("b", 2);
  for (int c = 0; c < copies; ++c) {
    io->add_output(std::format("y{}", c), static_cast<hhds::Port_id>(c + 3));
  }
  auto g = io->create_graph();
  auto drv = gu::create_typed_node(*g, Ntype_op::Sub);
  drv.set_subnode(dio);
  drv.attr(hhds::attrs::name).set("d");
  g->get_input_pin("a").connect_sink(drv.create_sink_pin("a"));
  auto cat = gu::create_typed_node(*g, Ntype_op::Concat);
  g->get_input_pin("b").connect_sink(gu::setup_sink_pid(cat, 0));  // the MSB lane
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 1));
  drv.create_driver_pin("y").connect_sink(gu::setup_sink_pid(cat, 2));  // the LSB lane: bit 0
  gu::create_const(*g, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, 3));
  auto bus = cat.create_driver_pin(0);
  gu::set_ubits(bus, 2);
  read_bus(*g, reader, bus, copies);

  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.splits, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_LE(Design::widest(*g), 4u);
  // Every reader reads a concat of the same two lanes: b, and the driver's bit through buffers only.
  const auto inputs = reader_inputs(*g);
  ASSERT_EQ(inputs.size(), static_cast<size_t>(copies));
  for (const auto& pin : inputs) {
    const auto node = pin.get_master_node();
    ASSERT_EQ(gu::type_op_of(node), Ntype_op::Concat);
    const auto lanes = gu::concat_lanes(node);
    ASSERT_EQ(lanes.size(), 2u);
    EXPECT_EQ(lanes[0].value, g->get_input_pin("b"));
    auto from = lanes[1].value;
    for (int steps = 0; from.get_master_node().get_name().starts_with("xf"); ++steps) {
      ASSERT_LT(steps, 8);
      EXPECT_EQ(from.get_master_node().get_name().find("_INV"), std::string_view::npos);
      from = from.get_master_node().get_sink_pin("A").get_driver_pin();
    }
    EXPECT_EQ(from, drv.get_driver_pin("y"));
  }
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.over, 0u);
  EXPECT_EQ(again.splits, 0u);
}

TEST(DesignFanout, ABusBitPastTheCapIsBufferedPerGroupOfReaders) {
  // A region drives a two-bit bus (two inverters) that 6 bus readers read bit 0 of: past the cap of 4 the bit is taken
  // out of the bus and set back in from a buffer of each group's own.
  Design d;
  const auto reader = bus_reader(d);
  auto dio = d.library.create_io("driver");
  dio->add_input("a", 1);
  dio->add_output("y", 2);
  dio->set_bits("y", 2);
  auto dg = dio->create_graph();
  auto cat = gu::create_typed_node(*dg, Ntype_op::Concat);
  for (int lane = 0; lane < 2; ++lane) {
    const auto inv = d.cell(*dg, "INVx1", std::format("g{}_INVx1", lane));
    dg->get_input_pin("a").connect_sink(inv.create_sink_pin("A"));
    inv.create_driver_pin("Y").connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * lane)));
    gu::create_const(*dg, *Dlop::create_integer(1)).connect_sink(gu::setup_sink_pid(cat, static_cast<hhds::Port_id>(2 * lane + 1)));
  }
  auto packed = cat.create_driver_pin(0);
  gu::set_ubits(packed, 2);
  packed.connect_sink(dg->get_output_pin("y"));
  constexpr int copies = 6;
  auto io = d.library.create_io("top");
  io->add_input("a", 1);
  for (int c = 0; c < copies; ++c) {
    io->add_output(std::format("y{}", c), static_cast<hhds::Port_id>(c + 2));
  }
  auto g = io->create_graph();
  auto drv = gu::create_typed_node(*g, Ntype_op::Sub);
  drv.set_subnode(dio);
  drv.attr(hhds::attrs::name).set("d");
  g->get_input_pin("a").connect_sink(drv.create_sink_pin("a"));
  const auto bus = drv.create_driver_pin("y");
  read_bus(*g, reader, bus, copies);

  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 1u);
  EXPECT_EQ(stats.bit_splits, 1u);
  EXPECT_EQ(stats.over, 0u);
  EXPECT_EQ(Design::buffers(*g), 2);
  EXPECT_LE(Design::widest(*g), 4u);
  // Every reader reads the bus with bit 0 set in from a buffer of the bus's own bit 0.
  const auto inputs = reader_inputs(*g);
  ASSERT_EQ(inputs.size(), static_cast<size_t>(copies));
  for (const auto& pin : inputs) {
    const auto set = pin.get_master_node();
    ASSERT_EQ(gu::type_op_of(set), Ntype_op::Set_mask);
    EXPECT_EQ(set.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Set_mask, "a")).get_driver_pin(), bus);
    const auto buffer = set.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Set_mask, "value")).get_driver_pin().get_master_node();
    ASSERT_TRUE(buffer.get_name().starts_with("xf"));
    EXPECT_EQ(buffer.get_name().find("_INV"), std::string_view::npos);
    const auto take = buffer.get_sink_pin("A").get_driver_pin().get_master_node();
    ASSERT_EQ(gu::type_op_of(take), Ntype_op::Get_mask);
    EXPECT_EQ(take.get_sink_pin(Ntype::get_sink_pid(Ntype_op::Get_mask, "a")).get_driver_pin(), bus);
  }
  const auto again = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(again.over, 0u);
}

TEST(DesignFanout, APrimaryInputIsNotBuffered) {
  Design d;
  const auto region = d.reader("reader", 3);
  d.top(region, 3, 3, false);
  const auto stats = tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 4);
  EXPECT_EQ(stats.nets, 0u);
  EXPECT_EQ(stats.buffers, 0u);
}

TEST(DesignFanout, ACapBelowTwoDisables) {
  Design d;
  const auto region = d.reader("reader", 3);
  d.top(region, 3, 3);
  EXPECT_EQ(tmap::bound_design_fanout(d.library, "top", d.inputs, d.cells, 1).buffers, 0u);
}
}  // namespace
