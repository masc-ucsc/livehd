// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "chain_order.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <ranges>
#include <vector>

#include "gtest/gtest.h"
#include "legroute_test_frame.hpp"

namespace livehd::placement {
namespace {
// A chain of inverters from one at the left end to one at the right end, with its stages at the given places in between.
struct Chain {
  Legroute_test_frame f{200, 16};
  std::vector<size_t> cells;
  explicit Chain(const std::vector<int64_t>& xs, const std::string& master = "inv") {
    cells.push_back(f.cell("dff", 0, 0));
    for (const auto x : xs) {
      cells.push_back(f.cell(master, x, 1000));
    }
    cells.push_back(f.cell("dff", 9000, 0));
    for (size_t i = 1; i < cells.size(); ++i) {
      f.net({
          {cells[i - 1],                i == 1 ? "Q" : "Y"},
          {    cells[i], i + 1 == cells.size() ? "D" : "A"}
      });
    }
  }
  double at(size_t i) const { return f.fp.components[cells[i]].place.x; }
  // The chain with these moves, in the order of its stages.
  std::vector<Cell_move> order(std::vector<Cell_move> moves) {
    order_chains(f.fp, f.tech, moves);
    for (const auto& move : moves) {
      auto& place = f.fp.components.at(move.component).place;
      EXPECT_TRUE(place.x != move.x || place.y != move.y);
      place.x = move.x;
      place.y = move.y;
    }
    return moves;
  }
  Cell_move move(size_t i, int64_t x) const { return {cells[i], x, 1000}; }
  std::vector<double> places() const {
    std::vector<double> all;
    for (size_t i = 0; i < cells.size(); ++i) {
      all.push_back(at(i));
    }
    return all;
  }
  double wire() const {
    double sum = 0;
    for (size_t i = 1; i < cells.size(); ++i) {
      sum += std::abs(at(i) - at(i - 1));
    }
    return sum;
  }
};

TEST(ChainOrder, AChainPassesEachOfItsPlacesOnce) {
  // Every other stage leaves for another tile.
  Chain chain({1000, 1000, 1100, 1100, 1200, 1200});
  const auto moves = chain.order({chain.move(1, 6000), chain.move(3, 6100), chain.move(5, 6200)});
  EXPECT_EQ(chain.places(), (std::vector<double>{0, 1000, 1100, 1200, 6000, 6100, 6200, 9000}));
  EXPECT_EQ(moves.size(), 5u);  // the first one stays
  EXPECT_DOUBLE_EQ(chain.wire(), 9000);
  auto again = moves;
  order_chains(chain.f.fp, chain.f.tech, again);
  EXPECT_TRUE(again.empty());
}

TEST(ChainOrder, AChainWithoutAMovedStageKeepsItsPlaces) {
  Chain chain({6000, 1000, 6000, 1100});
  EXPECT_TRUE(chain.order({}).empty());
  EXPECT_EQ(chain.order({chain.move(0, 100), chain.move(5, 9100)}).size(), 2u);
  EXPECT_EQ(chain.places(), (std::vector<double>{100, 6000, 1000, 6000, 1100, 9100}));
}

TEST(ChainOrder, OnlyFreeStagesOfOneMasterTradePlaces) {
  const std::vector<int64_t> xs{6000, 1000, 5000, 1900};
  {
    Chain chain(xs);  // nothing can pass the fixed second stage
    chain.f.fp.components[chain.cells[2]].place.status = physical::Status::FIXED;
    chain.order({chain.move(4, 2000)});
    EXPECT_EQ(chain.places(), (std::vector<double>{0, 6000, 1000, 2000, 5000, 9000}));
  }
  {
    Chain chain(xs);  // the wires of the net between the first two stages end at their pins
    chain.f.fp.nets[1].wires.edit().emplace_back();
    chain.order({chain.move(4, 2000)});
    EXPECT_EQ(chain.places(), (std::vector<double>{0, 6000, 1000, 2000, 5000, 9000}));
  }
  {
    Chain chain({2500, 4000, 2000, 2900});  // another footprint does not fit there
    chain.f.tech.macros["wide"] = chain.f.tech.macros["inv"];
    chain.f.tech.macros["wide"].width = .15;
    chain.f.fp.components[chain.cells[1]].macro = "wide";
    chain.f.fp.components[chain.cells[1]].place.width = 150;
    chain.order({chain.move(4, 3000)});
    EXPECT_EQ(chain.places(), (std::vector<double>{0, 2500, 2000, 3000, 4000, 9000}));
  }
}

TEST(ChainOrder, AStageWithTwoReadersEndsTheChain) {
  Chain chain({6000, 900, 7000, 1900});
  const auto reader = chain.f.cell("inv", 7000, 1000);
  chain.f.fp.nets[2].connections.push_back({chain.f.fp.components[reader].name, "A"});
  chain.order({chain.move(2, 1000), chain.move(4, 2000)});
  EXPECT_EQ(chain.places(), (std::vector<double>{0, 1000, 6000, 2000, 7000, 9000}));
}

TEST(ChainOrder, ARingHasNoFirstStage) {
  Legroute_test_frame f(200, 16);
  for (const auto x : {6000, 1000, 5000, 1900}) {
    f.cell("inv", x, 1000);
  }
  for (size_t i = 0; i < 4; ++i) {
    f.net({
        {          i, "Y"},
        {(i + 1) % 4, "A"}
    });
  }
  std::vector<Cell_move> moves{
      {3, 2000, 1000}
  };
  order_chains(f.fp, f.tech, moves);
  ASSERT_EQ(moves.size(), 1u);
  EXPECT_EQ(moves.front().component, 3u);
  EXPECT_EQ(moves.front().x, 2000);
}
}  // namespace
}  // namespace livehd::placement
