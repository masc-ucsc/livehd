// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cell_netlist.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "fanout_trees.hpp"
#include "gtest/gtest.h"

namespace livehd::synth {
namespace {

struct Buffer_tree : testing::Test {
  Cell_library library;
  uint32_t buffer = library.add({"BUF", {"A"}, "Y", 1, 0xAAAAAAAAAAAAAAAAULL});
  uint32_t invert = library.add({"INV", {"A"}, "Y", 1, 0x5555555555555555ULL});
  Cell_netlist net;

  Buffer_tree() {
    net.signals.resize(5);
    net.sources = {0};
    // Deliberately reverse the creation order: correctness cannot depend on
    // cells being sorted, even when two leaves share the intermediate buffer.
    net.cells = {
        {buffer, {2}, 4},
        {buffer, {2}, 3},
        {buffer, {1}, 2},
        {buffer, {0}, 1}
    };
    net.outputs = {3, 4};
  }
};

TEST_F(Buffer_tree, RemovesCompleteTerminalTree) {
  const auto aliases = net.boundary_buffer_aliases(library);
  EXPECT_EQ(aliases, (std::vector<uint32_t>{Cell_netlist::kNone, 0, 1, 2, 2}));
}

TEST_F(Buffer_tree, PreservesSharedDriverOfRealLogic) {
  net.cells.front().type = invert;
  const auto aliases = net.boundary_buffer_aliases(library);
  EXPECT_EQ(aliases, (std::vector<uint32_t>{Cell_netlist::kNone, Cell_netlist::kNone, Cell_netlist::kNone, 2, Cell_netlist::kNone}));
}

TEST_F(Buffer_tree, LatchInputsAreTerminalBoundaries) {
  net.outputs.clear();
  net.latches = {
      {0, 3, Cell_netlist::Init::zero}
  };
  const auto aliases = net.boundary_buffer_aliases(library);
  EXPECT_EQ(aliases, (std::vector<uint32_t>{Cell_netlist::kNone, 0, 1, 2, 2}));
}

TEST_F(Buffer_tree, KeepsEveryUpstreamBufferOfAnInternalSink) {
  net.cells.front().type = invert;
  net.outputs = {1, 2, 3, 4};
  const auto aliases = net.boundary_buffer_aliases(library);
  EXPECT_EQ(aliases[1], Cell_netlist::kNone);
  EXPECT_EQ(aliases[2], Cell_netlist::kNone);
  EXPECT_EQ(aliases[3], 2);
}

struct Fanout_tree : testing::Test {
  Cell_library library;
  uint32_t buffer = library.add({"BUFX2", {"A"}, "Y", 2, 0xAAAAAAAAAAAAAAAAULL});
  uint32_t small = library.add({"BUFX1", {"A"}, "Y", 1, 0xAAAAAAAAAAAAAAAAULL});
  uint32_t gate = library.add({
      "AND2", {"A", "B"},
       "Y", 3, 0x8888888888888888ULL
  });
  Cell_netlist net;

  // Signal 0 is a source read by `readers` AND2 cells.
  void build(uint32_t readers) {
    net.signals = {
        {Cell_netlist::Kind::source, 0}
    };
    net.sources = {0};
    for (uint32_t i = 0; i < readers; ++i) {
      net.signals.push_back({Cell_netlist::Kind::cell, i});
      net.cells.push_back({
          gate, {0, 0},
           i + 1
      });
      net.outputs.push_back(i + 1);
    }
  }
};

TEST_F(Fanout_tree, NarrowNetIsUntouched) {
  build(4);  // 8 pins, under a cap of 8
  const auto stats = realize_fanout_trees(net, library, 8);
  EXPECT_EQ(stats.buffers, 0U);
  EXPECT_EQ(net.cells.size(), 4U);
}

TEST_F(Fanout_tree, BalancedTreeBoundsEveryNet) {
  build(20);  // 40 pins on signal 0
  const auto stats = realize_fanout_trees(net, library, 4);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_GT(stats.buffers, 0U);
  for (const auto count : net.cell_readers()) {
    EXPECT_LE(count, 4U);
  }
  for (size_t i = 20; i < net.cells.size(); ++i) {  // the smallest buffer, one input
    EXPECT_EQ(net.cells[i].type, small);
    ASSERT_EQ(net.cells[i].fanins.size(), 1U);
  }
  EXPECT_EQ(stats.levels, 2U);  // 40 pins -> 10 buffers -> 3 buffers, which the root drives
}

TEST_F(Fanout_tree, RegionOutputsKeepReadingTheRoot) {
  build(6);
  net.outputs = {0};
  const auto before = net.outputs;
  realize_fanout_trees(net, library, 4);
  EXPECT_EQ(net.outputs, before);
}

TEST_F(Fanout_tree, LatchDataPinsAreLoads) {
  build(1);
  for (uint32_t i = 0; i < 6; ++i) {
    net.latches.push_back({Cell_netlist::kNone, 0, Cell_netlist::Init::none});
  }
  realize_fanout_trees(net, library, 4);
  EXPECT_LE(net.readers()[0], 4U);
  const auto aliases = net.boundary_buffer_aliases(library);
  for (const auto& latch : net.latches) {
    EXPECT_EQ(aliases[latch.d], Cell_netlist::kNone);
  }
}

TEST_F(Fanout_tree, ExemptsOnlyTheRequestedSource) {
  build(6);
  const std::vector<uint8_t> exempt{1};
  net.latches.resize(12, {Cell_netlist::kNone, 1, Cell_netlist::Init::none});
  library.select_fanout_buffer([&](uint32_t id) { return id == buffer ? 1.0F : 2.0F; });
  const auto stats = realize_fanout_trees(net, library, 4, exempt);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_EQ(net.cell_readers()[0], 12U);
  EXPECT_LE(net.readers()[1], 5U);  // four data loads plus the unchanged region output
  const auto aliases = net.boundary_buffer_aliases(library);
  for (size_t i = 6; i < net.cells.size(); ++i) {
    EXPECT_EQ(net.cells[i].type, buffer);
    EXPECT_EQ(aliases[net.cells[i].output], Cell_netlist::kNone);
  }
}

TEST_F(Fanout_tree, DeepestSinkGetsADirectSlot) {
  build(5);                      // Each AND initially reads the source twice.
  net.cells[0].fanins = {5, 5};  // Last cell now feeds the first; storage order is not topological.
  realize_fanout_trees(net, library, 4);
  EXPECT_EQ(net.cells[4].fanins, (std::vector<uint32_t>{0, 0}));
  EXPECT_NE(net.cells[1].fanins.back(), 0U);
}

TEST_F(Fanout_tree, CapBelowTwoDisables) {
  build(20);
  EXPECT_EQ(realize_fanout_trees(net, library, 1).buffers, 0U);
  EXPECT_EQ(realize_fanout_trees(net, library, 0).buffers, 0U);
}

// A library with delays: a cell's delay is a line over its load, the view Cell_library::characterize_trees takes.
struct Timed_tree : testing::Test {
  struct Row {
    float input_ff, unloaded_ps, slope;
  };
  Cell_library library;
  std::vector<Row> rows;
  Cell_netlist net;
  uint32_t add(std::string name, std::vector<std::string> pins, double area, uint64_t truth, Row row) {
    rows.push_back(row);
    return library.add({std::move(name), std::move(pins), "Y", area, truth});
  }
  uint32_t weak = add("INV1", {"A"}, 1, 0x5555555555555555ULL, {1, 2, 4});
  uint32_t strong = add("INV4", {"A"}, 4, 0x5555555555555555ULL, {4, 2, 1});
  uint32_t fast = add("BUF2", {"A"}, 2, 0xAAAAAAAAAAAAAAAAULL, {1, 10, 1});
  uint32_t big = add("BUF8", {"A"}, 4, 0xAAAAAAAAAAAAAAAAULL, {2, 10, 0.25F});
  uint32_t hold = add("HOLD", {"A"}, 1, 0xAAAAAAAAAAAAAAAAULL, {0.5F, 60, 6});
  uint32_t gate = add("AND2", {"A", "B"}, 3, 0x8888888888888888ULL, {1, 5, 3});
  static constexpr uint32_t kCap = 16;

  void SetUp() override {
    library.characterize_trees([&](uint32_t id, float load) { return rows[id].unloaded_ps + rows[id].slope * load; },
                               [&](uint32_t id) { return rows[id].input_ff; },
                               static_cast<float>(kCap));
  }
  uint32_t source() {
    net.signals.push_back({Cell_netlist::Kind::source, static_cast<uint32_t>(net.sources.size())});
    net.sources.push_back(static_cast<uint32_t>(net.signals.size() - 1));
    return net.sources.back();
  }
  uint32_t cell(uint32_t type, std::vector<uint32_t> fanins) {
    const auto output = static_cast<uint32_t>(net.signals.size());
    net.signals.push_back({Cell_netlist::Kind::cell, static_cast<uint32_t>(net.cells.size())});
    net.cells.push_back({type, std::move(fanins), output});
    return output;
  }
  // `count` AND2 cells that each read `signal` once (and `other`), every one a region output.
  void readers(uint32_t signal, uint32_t other, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
      net.outputs.push_back(cell(gate, {signal, other}));
    }
  }
  [[nodiscard]] uint32_t worst(const std::vector<uint8_t>& exempt) const {
    auto counts = net.cell_readers();
    for (size_t i = 0; i < exempt.size(); ++i) {
      if (exempt[i]) {
        counts[net.sources[i]] = 0;
      }
    }
    return *std::max_element(counts.begin(), counts.end());
  }
  [[nodiscard]] uint32_t cells_of(uint32_t type) const {
    return static_cast<uint32_t>(std::count_if(net.cells.begin(), net.cells.end(), [&](const auto& c) { return c.type == type; }));
  }
};

TEST_F(Timed_tree, TheLibraryKeepsTheBuffersWorthUsing) {
  ASSERT_TRUE(library.has_tree_drives());
  // The hold cell stays a candidate (nothing loads its driver less); the delay model never picks it.
  EXPECT_EQ(library.tree_buffers(), (std::vector<uint32_t>{hold, fast, big}));
  EXPECT_FLOAT_EQ(library.tree_drive(weak).slope, 4);
  EXPECT_FLOAT_EQ(library.tree_drive(big).unloaded_ps, 10);
}

TEST_F(Timed_tree, ALightNetIsUntouched) {
  const auto a = source(), b = source();
  readers(a, b, 3);
  const auto stats = realize_fanout_trees(net, library, kCap, std::vector<uint8_t>{0, 1});
  EXPECT_EQ(stats.nets, 0U);
  EXPECT_EQ(net.cells.size(), 3U);
}

TEST_F(Timed_tree, AWideNetGetsOneLevelOfRealBuffers) {
  const auto a = source(), b = source();
  readers(a, b, 28);
  const std::vector<uint8_t> exempt{0, 1};
  const auto stats = realize_fanout_trees(net, library, kCap, exempt);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_EQ(stats.levels, 1U);  // two buffers side by side, not one buffer behind another
  EXPECT_GE(stats.buffers, 2U);
  EXPECT_EQ(cells_of(hold), 0U);
  EXPECT_LE(worst(exempt), kCap);
  for (size_t i = 28; i < net.cells.size(); ++i) {
    EXPECT_EQ(net.cells[i].fanins, (std::vector<uint32_t>{a}));
  }
}

TEST_F(Timed_tree, AnExemptSourceIsNeverBuffered) {
  const auto a = source(), b = source();
  readers(a, b, 40);
  const auto stats = realize_fanout_trees(net, library, kCap, std::vector<uint8_t>{1, 1});
  EXPECT_EQ(stats.nets, 0U);
  EXPECT_EQ(net.cells.size(), 40U);
}

TEST_F(Timed_tree, ASmallCellOnPrimaryInputsIsCopied) {
  const auto a = source(), b = source();
  const auto inverted = cell(weak, {a});
  readers(inverted, b, 64);
  const std::vector<uint8_t> exempt{1, 1};
  const auto stats = realize_fanout_trees(net, library, kCap, exempt);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_EQ(stats.buffers, 0U);
  EXPECT_GE(stats.copies, 3U);  // at least four inverters, sixteen loads each
  EXPECT_EQ(cells_of(weak) + cells_of(strong), stats.copies + 1);
  EXPECT_LE(worst(exempt), kCap);
  EXPECT_EQ(net.outputs.size(), 64U);
}

TEST_F(Timed_tree, CopiesKeepTheirInputsUnderTheCap) {
  // The inverter's input is driven by logic that already has a full set of loads: copies would push it past the cap.
  const auto a = source(), b = source();
  const auto shared = cell(gate, {a, b});
  readers(shared, b, kCap - 1);
  const auto inverted = cell(weak, {shared});
  readers(inverted, b, 64);
  const std::vector<uint8_t> exempt{1, 1};
  realize_fanout_trees(net, library, kCap, exempt);
  EXPECT_LE(worst(exempt), kCap);
  EXPECT_EQ(net.outputs.size(), 64U + kCap - 1);
}

TEST_F(Timed_tree, MoreLoadsThanOneLevelReaches) {
  const auto a = source(), b = source();
  readers(a, b, 600);  // past 16 x 16
  const std::vector<uint8_t> exempt{0, 1};
  const auto stats = realize_fanout_trees(net, library, kCap, exempt);
  EXPECT_GE(stats.levels, 2U);
  EXPECT_LE(worst(exempt), kCap);
  EXPECT_EQ(cells_of(hold), 0U);
}

}  // namespace
}  // namespace livehd::synth
