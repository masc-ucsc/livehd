// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "cell_netlist.hpp"

#include <algorithm>
#include <limits>
#include <memory>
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

TEST_F(Fanout_tree, ARootCapBoundsOnlyTheRoot) {
  build(20);  // 40 pins on signal 0
  const std::vector<uint32_t> root_caps{3};
  const auto stats = realize_fanout_trees(net, library, 8, {}, false, root_caps);
  EXPECT_EQ(stats.nets, 1U);
  const auto counts = net.cell_readers();
  EXPECT_LE(counts[0], 3U);
  for (const auto count : counts) {
    EXPECT_LE(count, 8U);
  }
}

TEST_F(Fanout_tree, ARootCapTreesANetUnderTheWholeCap) {
  build(3);  // 6 pins: fits the cap of 8, not a share of 2
  const std::vector<uint32_t> root_caps{2};
  EXPECT_EQ(realize_fanout_trees(net, library, 8).nets, 0U);
  const auto stats = realize_fanout_trees(net, library, 8, {}, false, root_caps);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_LE(net.cell_readers()[0], 2U);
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

  void SetUp() override { characterize(); }
  void characterize() {
    library.characterize_trees([&](uint32_t id, float load) { return rows[id].unloaded_ps + rows[id].slope * load; },
                               [&](uint32_t id) { return rows[id].input_ff; }, static_cast<float>(kCap));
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
  uint32_t state() {
    net.signals.push_back({Cell_netlist::Kind::latch, static_cast<uint32_t>(net.latches.size())});
    net.latches.push_back({.q = static_cast<uint32_t>(net.signals.size() - 1)});
    return net.latches.back().q;
  }
  // When the last load of a tree of buffers switches after its root. The tree cells follow the first `cells` cells.
  [[nodiscard]] float slowest_load(uint32_t root, float slope, size_t cells) const {
    float pins = 0, behind = 0;
    for (size_t c = 0; c < net.cells.size(); ++c) {
      const auto& reader = net.cells[c];
      for (const auto s : reader.fanins) {
        pins += s == root ? library.tree_drive(reader.type).input_ff : 0;
      }
      if (c >= cells && reader.fanins.front() == root) {
        const auto& drive = library.tree_drive(reader.type);
        behind = std::max(behind, drive.unloaded_ps + slowest_load(reader.output, drive.slope, cells));
      }
    }
    return 1.5F * slope * pins + behind;
  }
  // Tree cells between `root` and the first input of a cell.
  [[nodiscard]] uint32_t stages(uint32_t root, uint32_t at) const {
    uint32_t count = 0;
    for (auto signal = net.cells[at].fanins.front(); signal != root; signal = net.cells[net.signals[signal].index].fanins.front()) {
      ++count;
    }
    return count;
  }
};

TEST_F(Timed_tree, AHigherCapIsNeverLater) {
  // The cap bounds a branch. It says nothing about how wide the best one is.
  for (const uint32_t loads : {20U, 64U, 96U, 200U}) {
    float before = std::numeric_limits<float>::infinity();
    for (const uint32_t cap : {4U, 8U, 16U, 32U, 64U}) {
      net = {};
      const auto a = source(), b = source();
      readers(a, b, loads);
      realize_fanout_trees(net, library, cap, std::vector<uint8_t>{0, 1});
      EXPECT_LE(worst({0, 1}), cap);
      const auto late = slowest_load(a, library.tree_typical_slope(), loads);
      EXPECT_LE(late, before + 0.01F) << loads << " loads, " << cap << " a stage";
      before = late;
    }
  }
}

TEST_F(Timed_tree, WiresMakeBranchesShorter) {
  const auto branch = [&](const Tree_context& context) {
    net = {};
    const auto a = source(), b = source();
    readers(a, b, 64);
    realize_fanout_trees(net, library, 64, std::vector<uint8_t>{0, 1}, false, {}, context);
    return worst({0, 1});
  };
  physical::Unplaced_wire wire;
  wire.cap_ff_um = 0.1;
  wire.fanout_um = {
      { 1,  1.},
      {64, 64.}
  };
  const auto pins_only = branch({});
  const auto light = branch({.wire = std::make_shared<physical::Unplaced_wire>(wire)});
  wire.res_ohm_um = 1000;
  const auto resistive = branch({.wire = std::make_shared<physical::Unplaced_wire>(wire)});
  EXPECT_LE(light, pins_only);
  EXPECT_LT(resistive, light);
}

TEST_F(Timed_tree, AWeakRegisterDrivesFewerBuffers) {
  const auto direct = [&](float slope) {
    net = {};
    const auto q = state(), b = source();
    readers(q, b, 64);
    realize_fanout_trees(net, library, 64, std::vector<uint8_t>{1}, false, {}, {.register_slope = slope});
    return net.cell_readers()[q];
  };
  EXPECT_GT(direct(0.25F), 1U);
  EXPECT_EQ(direct(12), 1U);
}

TEST_F(Timed_tree, LoadsCompeteByTheTimeBehindThem) {
  // One slow cell behind a load takes longer than three fast ones behind another.
  const auto a = source(), b = source();
  readers(a, b, 40);
  net.outputs[7] = cell(hold, {net.cells[7].output});
  auto chain = net.cells[9].output;
  for (int i = 0; i < 3; ++i) {
    chain = cell(strong, {chain});
  }
  net.outputs[9] = chain;
  realize_fanout_trees(net, library, kCap, std::vector<uint8_t>{0, 1}, false, std::vector<uint32_t>{2});  // room for one of them
  EXPECT_EQ(stages(a, 7), 0U);
  EXPECT_GT(stages(a, 9), 0U);
}

TEST_F(Timed_tree, ANetWithTimeToSpareStaysAsItIs) {
  for (const uint32_t length : {0U, 30U}) {
    net = {};
    const auto a = source(), b = source();
    readers(a, b, 12);
    auto chain = b;  // elsewhere in the region
    for (uint32_t i = 0; i < length; ++i) {
      chain = cell(gate, {chain, b});
    }
    net.outputs.push_back(chain);
    const auto stats = realize_fanout_trees(net, library, kCap, std::vector<uint8_t>{0, 1});
    EXPECT_EQ(stats.nets, length ? 0U : 1U);
  }
}

TEST_F(Timed_tree, TimeToSpareSavesArea) {
  // More loads than the cap: a tree is needed, but not the fastest one.
  std::vector<double> area;
  for (const uint32_t length : {0U, 30U}) {
    net = {};
    const auto a = source(), b = source();
    readers(a, b, 60);
    auto chain = b;
    for (uint32_t i = 0; i < length; ++i) {
      chain = cell(gate, {chain, b});
    }
    net.outputs.push_back(chain);
    const auto cells = net.cells.size();
    realize_fanout_trees(net, library, kCap, std::vector<uint8_t>{0, 1});
    EXPECT_LE(worst({0, 1}), kCap);
    double sum = 0;
    for (size_t c = cells; c < net.cells.size(); ++c) {
      sum += library.type(net.cells[c].type).area;
    }
    area.push_back(sum);
  }
  EXPECT_GT(area[1], 0);
  EXPECT_LT(area[1], area[0]);
}

TEST_F(Timed_tree, AnOutputThatIsDueEarlyComesFirst) {
  const auto direct = [&](bool dated) {
    net = {};
    const auto a = source(), b = source();
    readers(a, b, 40);
    Tree_context context;
    if (dated) {
      context.arrival = {0, 0};
      context.required.assign(40, 100);
      context.required[5] = 40;
    }
    realize_fanout_trees(net, library, kCap, std::vector<uint8_t>{0, 1}, false, {}, context);
    return stages(a, 5) == 0;
  };
  EXPECT_FALSE(direct(false));
  EXPECT_TRUE(direct(true));
}

TEST_F(Timed_tree, LargeDriveFamiliesMatchExhaustiveSelection) {
  // One slot on the root forces a single buffer or an inverter followed by a level of inverters. Make the
  // buffers slow enough that the pair wins whenever allowed. Scramble library order, area and intrinsic delay.
  library = {};
  rows.clear();
  gate = add("G", {"A", "B"}, 1, 0x8888888888888888ULL, {1, 1, 1});
  for (unsigned i = 0; i < 41; ++i) {
    const float cap = (1 + (17 * i) % 41) * 0.25F;
    const float offset = (i % 5) * 0.125F;
    const double area = 1 + i % 9;
    add("B" + std::to_string(i), {"A"}, area, 0xAAAAAAAAAAAAAAAAULL, {cap, 512 + offset, 2 / cap});
    add("I" + std::to_string(i), {"A"}, area, 0x5555555555555555ULL, {cap, 3 + offset, 1 / cap});
  }
  const std::vector<uint8_t> exempt{0, 1};
  const std::vector<uint32_t> root_caps{1};
  for (const float load : {0.125F, 0.5F, 1.F, 4.F, 8.F}) {
    rows[gate].input_ff = load;
    characterize();
    ASSERT_EQ(library.tree_buffers().size(), 41U);
    ASSERT_EQ(library.tree_inverters().size(), 41U);
    const float due = 512;
    for (bool cap_only : {true, false}) {
      net = {};
      const auto a = source(), b = source();
      readers(a, b, kCap);
      const auto stats = realize_fanout_trees(net, library, kCap, exempt, cap_only, root_caps);
      struct Choice {
        float cost = std::numeric_limits<float>::infinity(), late = 0;
        uint32_t first = 0, second = 0, branches = 0;
      };
      const auto cheapest = [&](float ps_per_area) {
        Choice best;
        const auto consider = [&](float late, uint32_t id, uint32_t leaf, uint32_t branches) {
          const auto area = library.type(id).area + (branches ? branches * library.type(leaf).area : 0);
          if (const float cost = late + ps_per_area * static_cast<float>(area); cost < best.cost) {
            best = {cost, late, id, leaf, branches};
          }
        };
        for (const auto id : cap_only ? library.tree_buffers() : library.tree_inverters()) {
          const auto& drive = library.tree_drive(id);
          const float at = 1.5F * library.tree_typical_slope() * drive.input_ff + drive.unloaded_ps;
          if (cap_only) {
            consider(at + 1.5F * drive.slope * (load * kCap) + due, id, 0, 0);
            continue;
          }
          // The largest share first.
          for (unsigned n = 1; n <= kCap; ++n) {
            const float share = load * ((kCap + n - 1) / n);
            for (const auto leaf : library.tree_inverters()) {
              const auto& inv = library.tree_drive(leaf);
              consider(at + 1.5F * drive.slope * (n * inv.input_ff) + inv.unloaded_ps + 1.5F * inv.slope * share + due, id, leaf, n);
            }
          }
        }
        return best;
      };
      // The trees that only keep the cap go by delay. The others also weigh their area against that of the region, here the gates,
      // and its time: that of the fastest tree and the gate behind it.
      const auto fastest = cheapest(0);
      const auto best = cap_only ? fastest : cheapest((fastest.late - due + rows[gate].unloaded_ps) / static_cast<float>(2 * kCap * library.type(gate).area));
      ASSERT_EQ(stats.buffers, 1 + best.branches);
      EXPECT_EQ(net.cells[kCap].type, best.first);
      if (best.branches) {
        EXPECT_EQ(net.cells[kCap + 1].type, best.second);
        EXPECT_EQ(stats.inverters, 1 + best.branches);
      }
      EXPECT_LE(worst(exempt), kCap);
    }
  }
}

TEST_F(Timed_tree, LighterBranchTakesTheSmallestCellMeetingTheFirstBranchDelay) {
  library = {};
  rows.clear();
  gate = add("G", {"A", "B"}, 1, 0x8888888888888888ULL, {1, 1, 1});
  const auto heavy = add("B0", {"A"}, 4, 0xAAAAAAAAAAAAAAAAULL, {1, 100, 1});
  add("B1", {"A"}, 1, 0xAAAAAAAAAAAAAAAAULL, {0.5F, 100, 1.25F});
  add("B2", {"A"}, 3, 0xAAAAAAAAAAAAAAAAULL, {0.75F, 100, 1.1F});
  const auto small = add("B3", {"A"}, 2, 0xAAAAAAAAAAAAAAAAULL, {0.875F, 100, 1.0625F});
  characterize();
  const auto a = source(), b = source();
  readers(a, b, 17);  // Nine loads on the first branch, eight on the second. B1 misses even at eight.
  const auto stats = realize_fanout_trees(net, library, kCap, std::vector<uint8_t>{0, 1}, true, std::vector<uint32_t>{2});
  ASSERT_EQ(stats.buffers, 2U);
  EXPECT_EQ(net.cells[17].type, heavy);
  EXPECT_EQ(net.cells[18].type, small);
}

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

// A library whose inverters are worth a stage each and whose buffers are worth two: buffers and inverters are one family
// of tree cells, and the delays pick the chain.
struct Inverter_tree : Timed_tree {
  uint32_t inv = add("INVF", {"A"}, 1, 0x5555555555555555ULL, {1, 4, 1});
  uint32_t inv_big = add("INVF4", {"A"}, 3, 0x5555555555555555ULL, {3, 4, 0.3F});
  uint32_t nand = add("NAND2", {"A", "B"}, 2, 0x7777777777777777ULL, {1, 3, 3});
  uint32_t nand_big = add("NAND2B", {"A", "B"}, 4, 0x7777777777777777ULL, {2, 3, 1.5F});
  // Too large to copy (a copy may cost 1.5 buffers): its tree is cells under it, or under its complement.
  uint32_t wide = add("OR2", {"A", "B"}, 9, 0xEEEEEEEEEEEEEEEEULL, {1, 5, 3});
  uint32_t nor = add("NOR2", {"A", "B"}, 2, 0x1111111111111111ULL, {1, 3, 3});
  uint32_t nor_big = add("NOR2B", {"A", "B"}, 4, 0x1111111111111111ULL, {2, 3, 1.5F});

  [[nodiscard]] bool inverting(uint32_t type) const { return library.is_inverter(type); }
  // Inversions between `root` and every load that was a reader of it: each must be even (odd when the root itself
  // became its complement). Walks back from each two-input reader through the single-input cells of the tree.
  void expect_polarity(uint32_t root, bool root_complemented, uint32_t first_reader, uint32_t reader_count) const {
    for (uint32_t c = first_reader; c < first_reader + reader_count; ++c) {
      uint32_t signal = net.cells[c].fanins.front();
      bool odd = root_complemented;
      for (uint32_t steps = 0; signal != root; ++steps) {
        ASSERT_LT(steps, 16U);
        ASSERT_EQ(net.signals[signal].kind, Cell_netlist::Kind::cell);
        const auto& via = net.cells[net.signals[signal].index];
        if (via.fanins.size() != 1) {  // a copy of the root: the root's function on the root's inputs
          ASSERT_EQ(net.signals[root].kind, Cell_netlist::Kind::cell);
          const auto& original = net.cells[net.signals[root].index];
          ASSERT_EQ(via.fanins, original.fanins) << "reader " << c << " left the tree";
          ASSERT_EQ(library.type(via.type).truth, library.type(original.type).truth);
          break;
        }
        odd ^= inverting(via.type);
        signal = via.fanins.front();
      }
      EXPECT_FALSE(odd) << "reader " << c << " reads the complement";
    }
  }
};

TEST_F(Inverter_tree, TheLibraryListsItsInverters) {
  // INV1 and INV4 of the base library lose to the fast pair on delay or slope at no lighter an input.
  for (const auto id : library.tree_inverters()) {
    EXPECT_TRUE(library.is_inverter(id));
  }
  EXPECT_NE(std::find(library.tree_inverters().begin(), library.tree_inverters().end(), inv), library.tree_inverters().end());
  EXPECT_NE(std::find(library.tree_inverters().begin(), library.tree_inverters().end(), inv_big), library.tree_inverters().end());
}

TEST_F(Inverter_tree, AnInverterIsChargedTheEdgeHalfABufferHides) {
  // A backend that times its cells behind an ideal edge says what a real one adds: 6 ps to an inverter, 4 ps to a
  // buffer. Buffers keep their numbers; an inverter, one stage where a buffer is two, gets 6 - 4/2.
  const float before = library.tree_drive(inv).unloaded_ps;
  const float buffer_before = library.tree_drive(fast).unloaded_ps;
  library.characterize_trees([&](uint32_t id, float load) { return rows[id].unloaded_ps + rows[id].slope * load; },
                             [&](uint32_t id) { return rows[id].input_ff; }, static_cast<float>(kCap),
                             [&](uint32_t id) { return library.is_inverter(id) ? 6.0F : 4.0F; });
  EXPECT_FLOAT_EQ(library.tree_drive(inv).unloaded_ps, before + 4);
  EXPECT_FLOAT_EQ(library.tree_drive(fast).unloaded_ps, buffer_before);
  EXPECT_FLOAT_EQ(library.tree_drive(gate).unloaded_ps, rows[gate].unloaded_ps);
}

TEST_F(Inverter_tree, ADeepTreeUsesInverterPairs) {
  const auto a = source(), b = source();
  readers(a, b, 600);  // two levels at least: a pair of inverter levels is two stages, a pair of buffer levels four
  const std::vector<uint8_t> exempt{0, 1};
  const auto stats = realize_fanout_trees(net, library, kCap, exempt);
  EXPECT_GE(stats.levels, 2U);
  EXPECT_GT(stats.inverters, 0U);
  EXPECT_EQ(stats.complemented, 0U);  // a source is no cell
  EXPECT_LE(worst(exempt), kCap);
  expect_polarity(a, false, 0, 600);
}

TEST_F(Inverter_tree, ARootBecomesItsComplementOverAnOddTree) {
  const auto a = source(), b = source();
  const auto root = cell(wide, {a, b});  // an OR2: its twin NOR2 plus one level of inverters
  readers(root, b, 64);
  const std::vector<uint8_t> exempt{1, 1};
  const auto stats = realize_fanout_trees(net, library, kCap, exempt);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_EQ(stats.complemented, 1U);
  EXPECT_EQ(stats.copies, 0U);
  const auto type = net.cells[0].type;
  EXPECT_TRUE(type == nor || type == nor_big);
  EXPECT_GT(stats.inverters, 0U);
  EXPECT_LE(worst(exempt), kCap);
  expect_polarity(root, true, 1, 64);
  for (uint32_t c = 1; c <= 64; ++c) {
    EXPECT_NE(net.cells[c].fanins.front(), root);  // only tree cells read an odd root
  }
}

TEST_F(Inverter_tree, ARegionOutputKeepsItsRoot) {
  const auto a = source(), b = source();
  const auto root = cell(wide, {a, b});
  readers(root, b, 64);
  net.outputs.push_back(root);
  const std::vector<uint8_t> exempt{1, 1};
  const auto stats = realize_fanout_trees(net, library, kCap, exempt);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_EQ(stats.complemented, 0U);
  EXPECT_EQ(net.cells[0].type, wide);
  EXPECT_LE(worst(exempt), kCap);
  expect_polarity(root, false, 1, 64);
}

TEST_F(Inverter_tree, AnOddLevelNeverLeavesALoneLoadOnItsSource) {
  // Every count from a handful to past one level: no reader may be left on an inverted source.
  for (const uint32_t count : {2U, 3U, 5U, 17U, 33U, 100U, 257U, 300U}) {
    for (const auto type : {gate, wide}) {
      net = {};
      const auto a = source(), b = source();
      const auto root = cell(type, {a, b});
      readers(root, b, count);
      const std::vector<uint8_t> exempt{1, 1};
      const auto stats = realize_fanout_trees(net, library, kCap, exempt);
      EXPECT_LE(worst(exempt), kCap) << count;
      EXPECT_TRUE(stats.complemented == 0 || stats.copies == 0) << count;
      expect_polarity(root, stats.complemented == 1, 1, count);
    }
  }
}

TEST_F(Inverter_tree, APlacementKeepsItsTreesBuffers) {
  const auto a = source(), b = source();
  const auto root = cell(gate, {a, b});
  readers(root, b, 600);
  const std::vector<uint8_t> exempt{1, 1};
  const auto stats = realize_fanout_trees(net, library, kCap, exempt, /*cap_only=*/true);
  EXPECT_EQ(stats.nets, 1U);
  EXPECT_EQ(stats.inverters, 0U);
  EXPECT_EQ(stats.complemented, 0U);
  EXPECT_EQ(cells_of(inv) + cells_of(inv_big), 0U);
  EXPECT_LE(worst(exempt), kCap);
}

}  // namespace
}  // namespace livehd::synth
