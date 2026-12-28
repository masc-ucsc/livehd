// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "row_seats.hpp"

#include <algorithm>
#include <random>
#include <vector>

#include "gtest/gtest.h"

namespace livehd::routing {
namespace {
using Seat = std::optional<std::pair<int64_t, int64_t>>;
constexpr int64_t kSite = 10, kRow = 100;

const auto anywhere = [](size_t, int64_t) { return true; };

TEST(RowSeats, LegalCellsStay) {
  // Rows that start off the origin's site grid. The first three cells abut.
  const std::vector<Row_stretch> rows{
      {   0, 5, 205},
      {kRow, 5, 205}
  };
  const std::vector<Floating_cell> cells{
      { 25,    0, 30},
      { 55,    0, 10},
      { 65,    0, 40},
      {185,    0, 20},
      { 35, kRow, 20}
  };
  const auto seats = seat_cells(rows, cells, kSite, anywhere);
  for (size_t c = 0; c < cells.size(); ++c) {
    EXPECT_EQ(seats[c], (Seat{
                            {cells[c].x, cells[c].y}
    }))
        << c;
  }
}

TEST(RowSeats, CellsThatOverlapMakeRoomForEachOther) {
  // Both want the same place: they share the movement instead of the last one taking all of it.
  const std::vector<Floating_cell> cells{
      {100, 0, 40},
      {100, 0, 40}
  };
  const auto seats = seat_cells(
      {
          {0, 0, 400}
  },
      cells, kSite, anywhere);
  EXPECT_EQ(seats[0], (Seat{
                          {80, 0}
  }));
  EXPECT_EQ(seats[1], (Seat{
                          {120, 0}
  }));
  // At the end of the row they have to move the same way.
  const auto packed = seat_cells(
      {
          {0, 0, 140}
  },
      cells, kSite, anywhere);
  EXPECT_EQ(packed[0], (Seat{
                           {60, 0}
  }));
  EXPECT_EQ(packed[1], (Seat{
                           {100, 0}
  }));
}

TEST(RowSeats, TheNextRowCanBeNearer) {
  const std::vector<Floating_cell> cells{
      {0,  0, 200},
      {0, 10, 200}
  };
  const auto seats = seat_cells(
      {
          {       0, 0, 400},
          {    kRow, 0, 400},
          {2 * kRow, 0, 400}
  },
      cells, kSite, anywhere);
  EXPECT_EQ(seats[0], (Seat{
                          {0, 0}
  }));
  EXPECT_EQ(seats[1], (Seat{
                          {0, kRow}
  }));  // 90 up, not 200 along the row
}

TEST(RowSeats, OnlyCellsPlacedInAMarginStandInIt) {
  const std::vector<Row_stretch> row{
      {0,   0, 200, false},
      {0, 200, 260,  true}
  };
  const std::vector<Floating_cell> cells{
      {190, 0, 30, false},
      {220, 0, 30,  true}
  };
  const auto seats = seat_cells(row, cells, kSite, anywhere);
  EXPECT_EQ(seats[0], (Seat{
                          {170, 0}
  }));
  EXPECT_EQ(seats[1], (Seat{
                          {220, 0}
  }));
}

TEST(RowSeats, ACellMayNotStandInEveryRow) {
  const std::vector<Floating_cell> cells{
      {50, 0, 20},
      {50, 0, 20}
  };
  const auto seats = seat_cells(
      {
          {   0, 0, 200},
          {kRow, 0, 200}
  },
      cells, kSite, [](size_t cell, int64_t y) { return cell == 0 || y == kRow; });
  EXPECT_EQ(seats[0], (Seat{
                          {50, 0}
  }));
  EXPECT_EQ(seats[1], (Seat{
                          {50, kRow}
  }));
  EXPECT_FALSE(seat_cells(
      {
          {0, 0, 200}
  },
      cells, kSite, [](size_t cell, int64_t) { return cell == 0; })[1]);
}

// Rows with room for the cells and nothing more: every cell gets a site, on the grid, inside its stretch, without overlap.
TEST(RowSeats, FillsRowsToTheLastSite) {
  std::mt19937 random(7);
  std::vector<Row_stretch> stretches;
  std::vector<Floating_cell> cells;
  for (int64_t row = 0; row < 12; ++row) {
    for (const auto& [lo, hi] : {
             std::pair<int64_t, int64_t>{  3, 203},
              {243, 403}
    }) {  // a macro or a tap between them
      stretches.push_back({row * kRow, lo, hi});
      for (int64_t used = 0; used < hi - lo; used += 2 * kSite) {
        cells.push_back({int64_t(random() % 400), int64_t(random() % (12 * kRow)), 2 * kSite});
      }
    }
  }
  const auto seats = seat_cells(stretches, cells, kSite, anywhere);
  std::vector<std::pair<int64_t, int64_t>> taken;  // row, x
  for (const auto& seat : seats) {
    ASSERT_TRUE(seat);
    const auto [x, y] = *seat;
    taken.emplace_back(y, x);
    EXPECT_TRUE(std::ranges::any_of(stretches, [&](const Row_stretch& s) { return s.y == y && s.lo <= x && x + 2 * kSite <= s.hi && (x - s.lo) % kSite == 0; }))
        << x << ' ' << y;
  }
  std::ranges::sort(taken);
  for (size_t i = 1; i < taken.size(); ++i) {
    EXPECT_TRUE(taken[i].first != taken[i - 1].first || taken[i].second >= taken[i - 1].second + 2 * kSite) << i;
  }
}

TEST(RowSeats, TheStretchBehindTheNextGapCanBeNearer) {
  const auto seats = seat_cells(
      {
          {   0,   0, 100},
          {   0, 110, 400},
          {kRow, 185, 400}
  },
      std::vector<Floating_cell>{{95, 40, 120}}, kSite, anywhere);
  EXPECT_EQ(seats[0], (Seat{
                          {110, 0}
  }));  // 15 and 40 away, not 90 and 60
}

TEST(RowSeats, ALegalCellAcrossTheEdgeOfAMarginStays) {
  const std::vector<Row_stretch> row{
      {0,   0, 200, false},
      {0, 200, 260,  true}
  };
  const auto seats = seat_cells(row,
                                std::vector<Floating_cell>{
                                    {180, 0, 40,  true},
                                    {150, 0, 40, false}
  },
                                kSite, anywhere);
  EXPECT_EQ(seats[0], (Seat{
                          {180, 0}
  }));
  EXPECT_EQ(seats[1], (Seat{
                          {140, 0}
  }));
}
}  // namespace
}  // namespace livehd::routing
