// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "macro_clearance.hpp"

#include <algorithm>
#include <utility>
#include <vector>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
// Cells of 2 x 2 around a macro that covers 32..64 in both directions of a 96 x 96 core. Every net has two pins, one on each cell
// of the pair, in the center of the cell.
class Floor {
public:
  explicit Floor(const std::vector<std::pair<double, double>>& cells, const std::vector<std::pair<int, int>>& nets) {
    d.layout.xh = d.layout.yh = 96;
    d.layout.site_width = 1;
    d.num_movable = int(cells.size());
    for (const auto& [x, y] : cells) {
      d.node_x.push_back(x);
      d.node_y.push_back(y);
    }
    d.node_size_x.assign(cells.size(), 2);
    d.node_size_y.assign(cells.size(), 2);
    d.node_macro.assign(cells.size(), 0);
    d.node_x.push_back(32);
    d.node_y.push_back(32);
    d.node_size_x.push_back(32);
    d.node_size_y.push_back(32);
    d.node_macro.push_back(1);
    std::vector<std::vector<int>> pins(d.node_x.size());
    for (const auto& [a, b] : nets) {
      for (const int node : {a, b}) {
        pins[size_t(node)].push_back(int(d.pin2node.size()));
        d.flat_net2pin.push_back(int(d.pin2node.size()));
        d.pin2node.push_back(node);
        d.pin2net.push_back(int(d.flat_net2pin_start.size()) - 1);
        d.pin_offset_x.push_back(1);
        d.pin_offset_y.push_back(1);
      }
      d.flat_net2pin_start.push_back(int(d.flat_net2pin.size()));
    }
    d.flat_node2pin_start = {0};
    for (const auto& mine : pins) {
      d.flat_node2pin.insert(d.flat_node2pin.end(), mine.begin(), mine.end());
      d.flat_node2pin_start.push_back(int(d.flat_node2pin.size()));
    }
    d.net_weights.assign(nets.size(), 1);
    d.net_mask.assign(nets.size(), 1);
  }
  void macro(double x, double y, double w, double h) {
    d.node_x.push_back(x);
    d.node_y.push_back(y);
    d.node_size_x.push_back(w);
    d.node_size_y.push_back(h);
    d.node_macro.push_back(1);
    d.flat_node2pin_start.push_back(d.flat_node2pin_start.back());
  }
  // The second pin of this net is late: it pulls its driver.
  void pull(size_t net, double weight) {
    if (!d.pin_timing) {
      d.pin_timing.emplace();
      d.pin_timing->driver.assign(d.pin2node.size(), -1);
      d.pin_timing->weight.assign(d.pin2node.size(), 0);
      d.pin_timing->coefficient = 1;
    }
    d.pin_timing->driver[2 * net + 1] = int(2 * net);
    d.pin_timing->weight[2 * net + 1] = weight;
  }
  // A placement blockage at the right side of the macro, up to x.
  void block(double x, DreamPlace::native::PlacementMask kind) {
    d.node_placement_mask.assign(d.node_x.size(), DreamPlace::native::PlacementMask::none);
    d.node_placement_mask.push_back(kind);
    d.node_x.push_back(64);
    d.node_y.push_back(32);
    d.node_size_x.push_back(x - 64);
    d.node_size_y.push_back(32);
    d.node_macro.push_back(1);
    d.flat_node2pin_start.push_back(d.flat_node2pin_start.back());
  }
  bool on_macro(size_t cell, double halo = 0) const {
    return d.node_x[cell] < 64 + halo && d.node_x[cell] + 2 > 32 - halo && d.node_y[cell] < 64 + halo && d.node_y[cell] + 2 > 32 - halo;
  }
  DreamPlace::native::Design d;
};
}  // namespace

TEST(MacroClearance, OnlyCellsOnAMacroMove) {
  Floor floor(
      {
          {10, 10},
          {40, 47},
          {30, 47}
  },
      {{0, 2}});
  EXPECT_EQ(clear_macros(floor.d, .7), 1u);
  EXPECT_FALSE(floor.on_macro(1));
  EXPECT_EQ(floor.d.node_x[1], 30);  // over the nearest edge, without a net that says otherwise
  EXPECT_NEAR(floor.d.node_y[1], 47, 1);
  EXPECT_EQ(floor.d.node_x[0], 10);
  EXPECT_EQ(floor.d.node_x[2], 30);
  EXPECT_EQ(floor.d.node_x[3], 32);
  const auto placed = floor.d;
  EXPECT_EQ(clear_macros(floor.d, .7), 0u);
  EXPECT_EQ(floor.d.node_x, placed.node_x);
  EXPECT_EQ(floor.d.node_y, placed.node_y);
}

// The bins of the search are four rows wide. A cell can be wider, and reach a macro from the bin before it.
TEST(MacroClearance, AWideCellStaysOffTheMacroBesideItsBin) {
  Floor floor(
      {
          {40, 47},
          {24, 47}
  },
      {{0, 1}});
  floor.d.node_size_x[0] = 10;
  EXPECT_EQ(clear_macros(floor.d, .7), 1u);
  const double x = floor.d.node_x[0], y = floor.d.node_y[0];
  EXPECT_TRUE(x + 10 <= 32 || x >= 64 || y + 2 <= 32 || y >= 64) << x << ' ' << y;
}

// Only the macros near a cell are looked at. None may be missed, whatever their sizes, and the cell may be wider than a small macro.
TEST(MacroClearance, AmongManyMacrosEveryCellEndsBesideAllOfThem) {
  std::vector<std::pair<double, double>> cells;
  for (int i = 0; i < 400; ++i) {
    cells.emplace_back(i * 211 % 620, i * 97 % 620);
  }
  Floor floor(cells, {});
  floor.d.layout.xh = floor.d.layout.yh = 640;
  for (size_t i = 0; i < cells.size(); i += 3) {
    floor.d.node_size_x[i] = 20;
  }
  for (int r = 0; r < 9; ++r) {
    for (int c = 0; c < 9; ++c) {
      if (r > 0 || c > 0) {  // the first one is there
        floor.macro(32 + 64 * c, 32 + 64 * r, 4 + (7 * c + 3 * r) % 40, 4 + (5 * r + c) % 40);
      }
    }
  }
  floor.macro(8, 610, 600, 6);  // along the whole core
  const auto on_any = [&](size_t cell) {
    const auto& d = floor.d;
    for (size_t m = cells.size(); m < d.node_x.size(); ++m) {
      if (d.node_x[cell] < d.node_x[m] + d.node_size_x[m] && d.node_x[cell] + d.node_size_x[cell] > d.node_x[m]
          && d.node_y[cell] < d.node_y[m] + d.node_size_y[m] && d.node_y[cell] + d.node_size_y[cell] > d.node_y[m]) {
        return true;
      }
    }
    return false;
  };
  const auto before = floor.d;
  std::vector<size_t> on;
  for (size_t i = 0; i < cells.size(); ++i) {
    if (on_any(i)) {
      on.push_back(i);
    }
  }
  ASSERT_GT(on.size(), 50u);
  ASSERT_LT(on.size(), 350u);
  EXPECT_EQ(clear_macros(floor.d, .7), on.size());
  for (size_t i = 0; i < cells.size(); ++i) {
    EXPECT_FALSE(on_any(i)) << i << ' ' << floor.d.node_x[i] << ' ' << floor.d.node_y[i];
    if (!std::ranges::binary_search(on, i)) {
      EXPECT_EQ(floor.d.node_x[i], before.node_x[i]);
      EXPECT_EQ(floor.d.node_y[i], before.node_y[i]);
    }
  }
}

TEST(MacroClearance, ACellLeavesTowardsItsNets) {
  // A little closer to the left edge, but everything it connects to is on the right.
  Floor floor(
      {
          {45, 47},
          {80, 47},
          {80, 50}
  },
      {{0, 1}, {0, 2}});
  EXPECT_EQ(clear_macros(floor.d, .7), 1u);
  EXPECT_FALSE(floor.on_macro(0));
  EXPECT_GE(floor.d.node_x[0], 64);
  // A net left out of the placement doesn't count.
  Floor masked(
      {
          {45, 47},
          {80, 47},
          {80, 50},
          {10, 47}
  },
      {{0, 1}, {0, 2}, {0, 3}});
  masked.d.net_mask = {0, 0, 1};
  EXPECT_EQ(clear_macros(masked.d, .7), 1u);
  EXPECT_LE(masked.d.node_x[0], 30);
}

TEST(MacroClearance, AReaderOnASlowPathDecidesTheSide) {
  // Two nets to the left and one to the right, whose reader is late.
  const std::vector<std::pair<double, double>> cells{
      {45, 47},
      {10, 47},
      {10, 50},
      {80, 47}
  };
  const std::vector<std::pair<int, int>> nets{
      {0, 1},
      {0, 2},
      {0, 3}
  };
  Floor plain(cells, nets);
  EXPECT_EQ(clear_macros(plain.d, .7), 1u);
  EXPECT_LE(plain.d.node_x[0], 30);
  Floor timed(cells, nets);
  timed.pull(2, 4);
  EXPECT_EQ(clear_macros(timed.d, .7), 1u);
  EXPECT_GE(timed.d.node_x[0], 64);
  // The integrated pull from x=30 to x=64 saves less than the extra 34 units of wire on the left.
  // Charging the peak pull over the entire distance would incorrectly send the cell to the right.
  Floor growing(cells, nets);
  growing.pull(2, .34);
  growing.d.pin_timing->growth_distance = 25;
  growing.d.pin_timing->growth_limit = 100;
  EXPECT_EQ(clear_macros(growing.d, .7), 1u);
  EXPECT_LE(growing.d.node_x[0], 30);
  // The same for a net with the weight of a slow path.
  Floor weighted(cells, nets);
  weighted.d.net_weights[2] = 4;
  EXPECT_EQ(clear_macros(weighted.d, .7), 1u);
  EXPECT_GE(weighted.d.node_x[0], 64);
}

TEST(MacroClearance, TheSlowestPathChoosesFirst) {
  // Room for a few cells per bin at this density: the cells in front of the late one would take what is close to its reader.
  std::vector<std::pair<double, double>> cells(24, {50, 47});
  std::vector<std::pair<int, int>> nets;
  cells.emplace_back(70, 47);
  const int reader = int(cells.size()) - 1;
  for (int i = 0; i < reader; ++i) {
    nets.emplace_back(i, reader);
  }
  const auto way = [&](const Floor& floor, size_t cell) {
    return std::abs(floor.d.node_x[cell] - floor.d.node_x[size_t(reader)]) + std::abs(floor.d.node_y[cell] - floor.d.node_y[size_t(reader)]);
  };
  Floor plain(cells, nets);
  EXPECT_EQ(clear_macros(plain.d, .3), 24u);
  Floor timed(cells, nets);
  timed.pull(23, 1);
  EXPECT_EQ(clear_macros(timed.d, .3), 24u);
  EXPECT_LT(way(timed, 23), way(plain, 23));
  for (size_t i = 0; i < 24; ++i) {
    EXPECT_FALSE(timed.on_macro(i));
    EXPECT_LE(way(timed, 23), way(timed, i));
  }
}

// A soft blockage covers the channel beside the macro. The clock tree that was planned there keeps its place, logic does not. A hard
// blockage has no sites for either.
TEST(MacroClearance, OnlyTheInitialPlacementLeavesASoftBlockage) {
  using Mask = DreamPlace::native::PlacementMask;
  const std::vector<std::pair<double, double>> cells{
      {70, 47}, // logic
      {70, 40}, // a clock buffer beside the macro
      {60, 50}, // one on the macro
      {90, 50}
  };
  const std::vector<std::pair<int, int>> nets{
      {2, 3}
  };
  Late_cells late;
  late.cell = {false, true, true, false};
  Floor soft(cells, nets);
  soft.block(80, Mask::soft);
  EXPECT_EQ(clear_macros(soft.d, .7, late), 2u);
  EXPECT_TRUE(soft.d.node_x[0] >= 80 || soft.d.node_y[0] + 2 <= 32 || soft.d.node_y[0] >= 64) << soft.d.node_x[0] << ' ' << soft.d.node_y[0];
  EXPECT_EQ(soft.d.node_x[1], 70);
  EXPECT_EQ(soft.d.node_y[1], 40);
  EXPECT_FALSE(soft.on_macro(2));
  EXPECT_EQ(clear_macros(soft.d, .7, late), 0u);
  Floor all(cells, nets);
  all.block(80, Mask::soft);
  EXPECT_EQ(clear_macros(all.d, .7), 3u);
  Floor hard(cells, nets);
  hard.block(80, Mask::hard);
  late.closed.push_back({64, 32, 80, 64});
  EXPECT_EQ(clear_macros(hard.d, .7, late), 3u);
  for (size_t i = 0; i < 3; ++i) {
    const double x = hard.d.node_x[i], y = hard.d.node_y[i];
    EXPECT_TRUE(x + 2 <= 32 || x >= 80 || y + 2 <= 32 || y >= 64) << i << ": " << x << ' ' << y;
  }
}

// The halo keeps space for the wires to the pins of the macro. The clock tree and the repeaters of long wires have to pass there, and
// global placement keeps the other cells out. Only the macro itself is in the way of these cells.
TEST(MacroClearance, LateCellsStayInTheHalo) {
  Floor floor(
      {
          {66, 47}, // logic
          {66, 40}, // a clock buffer in the halo
          {64, 50}, // a repeater right beside the macro
          {63, 60}, // one that overlaps the macro
          {90, 50}
  },
      {{0, 4}});
  floor.d.node_halo_x.assign(floor.d.node_x.size(), 0);
  floor.d.node_halo_y.assign(floor.d.node_x.size(), 0);
  floor.d.node_halo_x.back() = floor.d.node_halo_y.back() = 8;
  Late_cells late;
  late.cell = {false, true, true, true, false};
  EXPECT_EQ(clear_macros(floor.d, .7, late), 2u);
  EXPECT_FALSE(floor.on_macro(0, 8));
  EXPECT_EQ(floor.d.node_x[1], 66);
  EXPECT_EQ(floor.d.node_x[2], 64);
  EXPECT_EQ(floor.d.node_x[3], 64) << "it only leaves the macro";
  // A place without sites in the halo is closed for them too.
  late.closed.push_back({64, 32, 70, 45});
  EXPECT_EQ(clear_macros(floor.d, .7, late), 1u);
  EXPECT_TRUE(floor.d.node_x[1] >= 70 || floor.d.node_y[1] >= 45) << floor.d.node_x[1] << ' ' << floor.d.node_y[1];
}

// Where the legalizer keeps the halos free of every cell, a late cell has to move before anything measures it there. A soft blockage still
// only keeps the initial placement out.
TEST(MacroClearance, LateCellsLeaveAHaloThatTheLegalizerCloses) {
  Floor floor(
      {
          {66, 40},
          {84, 40}
  },
      {});
  floor.block(90, DreamPlace::native::PlacementMask::soft);
  floor.d.node_halo_x.assign(floor.d.node_x.size(), 0);
  floor.d.node_halo_x[2] = 8;  // of the macro
  floor.d.node_halo_y = floor.d.node_halo_x;
  Late_cells late;
  late.cell = {true, true};
  late.halos = false;
  EXPECT_EQ(clear_macros(floor.d, .7, late), 1u);
  EXPECT_FALSE(floor.on_macro(0, 8)) << floor.d.node_x[0] << ' ' << floor.d.node_y[0];
  EXPECT_EQ(floor.d.node_x[1], 84);
  // The wider side of a halo is an exclusion beside the macro.
  Floor wide(
      {
          {66, 40},
          {84, 40}
  },
      {});
  wide.block(80, DreamPlace::native::PlacementMask::hard);
  late.halos = true;
  EXPECT_EQ(clear_macros(wide.d, .7, late), 0u);
  late.halos = false;
  EXPECT_EQ(clear_macros(wide.d, .7, late), 1u);
  EXPECT_TRUE(wide.d.node_y[0] + 2 <= 32 || wide.d.node_y[0] >= 64 || wide.d.node_x[0] >= 80) << wide.d.node_x[0] << ' ' << wide.d.node_y[0];
  EXPECT_EQ(wide.d.node_x[1], 84);
}

TEST(MacroClearance, KeepsTheHaloTheDensityAndTheAllowedArea) {
  std::vector<std::pair<double, double>> cells(40, {62, 47});
  Floor floor(cells, {});
  floor.d.node_halo_x.assign(floor.d.node_x.size(), 0);
  floor.d.node_halo_y.assign(floor.d.node_x.size(), 0);
  floor.d.node_halo_x.back() = floor.d.node_halo_y.back() = 3;
  EXPECT_EQ(clear_macros(floor.d, .5), 40u);
  std::vector<double> used(12 * 12, 0);
  for (size_t i = 0; i < 40; ++i) {
    EXPECT_FALSE(floor.on_macro(i, 3));
    used[size_t((floor.d.node_y[i] + 1) / 8) * 12 + size_t((floor.d.node_x[i] + 1) / 8)] += 4;
  }
  for (const double area : used) {
    EXPECT_LE(area, .5 * 8 * 8);
  }
  // A cell that must stay left of the macro goes there, however far it is.
  Floor bound(
      {
          {62, 47},
          {80, 47}
  },
      {{0, 1}});
  bound.d.node_boxes.assign(3, {0, 0, 94, 94});
  bound.d.node_boxes[0].xh = 28;
  EXPECT_EQ(clear_macros(bound.d, .5), 1u);
  EXPECT_LE(bound.d.node_x[0], 28);
  // No room at all: the cell stays for global placement.
  Floor full(
      {
          {45, 47}
  },
      {});
  EXPECT_EQ(clear_macros(full.d, 0), 0u);
  EXPECT_EQ(full.d.node_x[0], 45);
}
}  // namespace livehd::placement
