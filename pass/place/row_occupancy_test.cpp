// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include "row_occupancy.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>

#include "gtest/gtest.h"

namespace livehd::placement {
namespace {
namespace ph = physical;
using Gaps = std::map<int64_t, int64_t>;
std::string text(const Gaps& gaps) {
  std::string result;
  for (const auto& [lo, hi] : gaps) {
    result += (result.empty() ? "" : " ") + std::to_string(lo) + "-" + std::to_string(hi);
  }
  return result;
}
ph::Technology technology() {
  ph::Technology tech;
  tech.dbu = 100;
  tech.sites["site"] = {1, 1, true};
  for (const char* klass : {"CORE", "CORE WELLTAP", "BLOCK"}) {
    auto& m = tech.macros[klass];
    m.width = m.height = 2;
    m.klass = klass;
    m.site = "site";
  }
  return tech;
}
ph::Component component(std::string name, std::string macro, ph::Status status) {
  Ann_place p(300, 100, 200, 200);
  p.status = status;
  return {std::move(name), std::move(macro), p};
}
}  // namespace

TEST(RowOccupancy, SubtractGapsSplitsTrimsAndIgnoresDisjointRanges) {
  Gaps gaps;
  gaps.emplace(0, 10);
  gaps.emplace(12, 20);
  subtract_gaps(gaps, 5, 14);
  EXPECT_EQ(text(gaps), "0-5 14-20");
  subtract_gaps(gaps, 0, 5);
  EXPECT_EQ(text(gaps), "14-20");
  subtract_gaps(gaps, 20, 25);
  subtract_gaps(gaps, 10, 14);
  EXPECT_EQ(text(gaps), "14-20");
}

TEST(RowOccupancy, ChunkWishesKeepBodiesInsideTheRowsAndOutOfOtherWorkers) {
  auto tech = technology();
  tech.macros.at("CORE").height = 1;
  ph::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 1200, 400};
  fp.rows = {
      {"a", "site", 100, 100, 10, 100, ph::Orientation::N},
      {"b", "site", 100, 200, 10, 100, ph::Orientation::N}
  };
  fp.blockages.push_back({false, "", {{700, 200, 1100, 300}}});
  for (const auto& [x, y] : {
           std::pair{ 99, 100},
           {951, 100},
           {510, 200},
           {112, 145},
           {700, 320}
  }) {
    Ann_place p(x, y, 200, 100);
    p.status = ph::Status::PLACED;
    fp.components.push_back({std::to_string(fp.components.size()), "CORE", p});
  }
  EXPECT_EQ(project_chunk_wishes(tech, fp, 1), (std::vector<size_t>{1, 2, 4}));
  EXPECT_EQ(fp.components[0].place.x, 99);
  EXPECT_EQ(fp.components[1].place.x, 900);
  EXPECT_EQ(fp.components[2].place.x, 500);
  EXPECT_EQ(fp.components[3].place.y, 145);
  EXPECT_EQ(fp.components[4].place.y, 100);
  EXPECT_TRUE(project_chunk_wishes(tech, fp, 1).empty());
  fp.blockages.push_back({false, "", {{100, 100, 1100, 300}}});
  EXPECT_THROW(project_chunk_wishes(tech, fp, 1), std::invalid_argument);
}

TEST(RowOccupancy, RowsClipInwardToTheDieSortAndRejectMalformedFrames) {
  const auto tech = technology();
  ph::Floorplan fp;
  fp.dbu = 100;
  fp.die = {50, 0, 1000, 300};
  fp.rows = {
      {   "top", "site", 0, 200, 8, 100,  ph::Orientation::N},
      {"bottom", "site", 0,   0, 8, 100,  ph::Orientation::N},
      { "above", "site", 0, 300, 8, 100, ph::Orientation::FS},
  };
  const auto rows = row_gaps(tech, fp, "owner");
  ASSERT_EQ(rows.size(), 2);
  EXPECT_EQ(rows[0].source, 1);
  EXPECT_EQ(rows[1].source, 0);
  EXPECT_EQ(rows[0].height, 100);
  EXPECT_EQ(text(rows[0].free), "1-8");  // site 0 straddles the die edge
  EXPECT_EQ(gap_rect(rows[1], 1, 8), (ph::Rect{100, 200, 800, 300}));
  EXPECT_EQ(gaps_extent(rows), (ph::Rect{100, 0, 800, 300}));

  auto unknown = fp;
  unknown.rows[0].site = "missing";
  auto overlapping = fp;
  overlapping.rows[0].y = 50;
  auto outside = fp;
  outside.die = {0, 0, 1000, 50};
  for (const auto& [frame, message] : {
           std::pair{    &unknown,                    "owner requires valid row sites"},
           std::pair{&overlapping, "owner does not accept overlapping row definitions"},
           std::pair{    &outside,                          "owner has no usable rows"},
  }) {
    try {
      row_gaps(tech, *frame, "owner");
      ADD_FAILURE() << message;
    } catch (const std::invalid_argument& e) {
      EXPECT_STREQ(e.what(), message);
    }
  }
}

TEST(RowOccupancy, ReservationCoversEveryOverlappedRowAndPartialSite) {
  const auto tech = technology();
  ph::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 1000, 300};
  for (int y = 0; y < 3; ++y) {
    fp.rows.push_back({"r" + std::to_string(y), "site", 0, y * 100, 10, 100, ph::Orientation::N});
  }
  auto rows = row_gaps(tech, fp, "owner");
  reserve_gaps(rows, {250, 50, 420, 200});
  EXPECT_EQ(text(rows[0].free), "0-2 5-10");
  EXPECT_EQ(text(rows[1].free), "0-2 5-10");
  EXPECT_EQ(text(rows[2].free), "0-10");
}

TEST(RowOccupancy, NearestSitePreservesTiesAndSkipsGapsNarrowerThanPadding) {
  auto tech = technology();
  auto master = tech.macros.at("CORE");
  master.height = 1;
  ph::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 3000, 300};
  for (int y : {200, 0, 100}) {
    fp.rows.push_back({"r" + std::to_string(y), "site", 0, y, 30, 100, ph::Orientation::N});
  }
  auto rows = row_gaps(tech, fp, "owner");
  reserve_gaps(rows, {800, 0, 1500, 300});
  reserve_gaps(rows, {1700, 100, 1800, 200});
  // Exhaust all legal origins as a reference, including equal row distances.
  for (int padding : {0, 1, 2}) {
    for (int cx = -120; cx < 3150; cx += 100) {
      for (int cy : {-100, 0, 50, 150, 200, 400}) {
        std::tuple<int64_t, int64_t, int64_t> expected{std::numeric_limits<int64_t>::max(), 0, 0};
        for (const auto& row : rows) {
          for (const auto& [lo, hi] : row.free) {
            for (auto s = lo + padding; s + 2 + padding <= hi; ++s) {
              const auto x = row.x + s * row.step;
              expected = std::min(expected, std::tuple{std::abs(x - cx) + std::abs(row.y - cy), row.y, x});
            }
          }
        }
        const auto got = closest_free_site(fp, rows, master, cx, cy, padding);
        ASSERT_TRUE(got);
        EXPECT_EQ(got->y, std::get<1>(expected));
        EXPECT_EQ(got->x, std::get<2>(expected));
      }
    }
  }
}

TEST(RowOccupancy, TallEarlierSegmentStillReservesSitesAboveShorterRows) {
  auto tech = technology();
  tech.sites["tall"] = {1, 3, true};
  ph::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 3000, 300};
  fp.rows = {
      {"t", "tall",    0,   0, 10, 100, ph::Orientation::N},
      {"s", "site", 1000, 100, 10, 100, ph::Orientation::N}
  };
  auto rows = row_gaps(tech, fp, "owner");
  reserve_gaps(rows, {300, 220, 500, 230});
  EXPECT_EQ(text(rows.front().free), "0-3 5-10");
  EXPECT_EQ(text(rows.back().free), "0-10");
}

TEST(RowOccupancy, FrameRolesAndReservedRectangles) {
  auto tech = technology();
  tech.macros["mask"].klass = "BLOCK";
  ph::Component soft{"__lhd_frame_mask_soft_0", "mask", Ann_place(0, 0, 100, 100)};
  soft.place.status = ph::Status::FIXED;
  auto hard = soft;
  hard.name = "__lhd_frame_mask_hard_0";
  EXPECT_EQ(frame_role(tech, soft), Frame_role::ignored);
  EXPECT_EQ(frame_role(tech, hard), Frame_role::obstacle);
  EXPECT_EQ(obstacle_rect(tech, hard, 30, 40), (ph::Rect{0, 0, 100, 100}));  // masks carry no halo

  const auto macro = component("m", "BLOCK", ph::Status::FIXED);
  EXPECT_EQ(frame_role(tech, macro), Frame_role::obstacle);
  EXPECT_EQ(obstacle_rect(tech, macro, 30, 40), (ph::Rect{270, 60, 530, 340}));
  auto read = macro;
  read.place.width = read.place.height = 0;  // a DEF has no dimensions
  EXPECT_EQ(obstacle_rect(tech, read, 30, 40), (ph::Rect{270, 60, 530, 340}));
  const auto tap = component("t", "CORE WELLTAP", ph::Status::FIXED);
  EXPECT_TRUE(fixed_physical_cell(tap, tech.macros.at("CORE WELLTAP")));
  EXPECT_EQ(frame_role(tech, tap), Frame_role::obstacle);
  EXPECT_EQ(obstacle_rect(tech, tap, 30, 40), (ph::Rect{300, 100, 500, 300}));
  EXPECT_EQ(frame_role(tech, component("u", "CORE WELLTAP", ph::Status::PLACED)), Frame_role::movable);

  const auto fixed = component("f", "CORE", ph::Status::LOCKED);
  EXPECT_EQ(frame_role(tech, fixed), Frame_role::fixed_logic);
  EXPECT_EQ(padded_rect(tech, fixed, 2), (ph::Rect{100, 100, 700, 300}));
  EXPECT_EQ(frame_role(tech, component("p", "CORE", ph::Status::PLACED)), Frame_role::movable);
  tech.macros["CORE"].site = "missing";
  EXPECT_THROW(padded_rect(tech, fixed, 1), std::invalid_argument);
}

TEST(RowOccupancy, TerminalRowsRespectEachSideOfAMacroReserve) {
  const auto tech = technology();
  ph::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 1000, 500};
  for (int y = 0; y < 5; ++y) {
    fp.rows.push_back({"r" + std::to_string(y), "site", 0, y * 100, 10, 100, ph::Orientation::N});
  }
  fp.components = {component("m", "BLOCK", ph::Status::FIXED)};
  Occupancy_controls controls;
  controls.bins_x = controls.bins_y = 1;
  controls.macro_halos["m"] = {100, 0, 200, 100};
  const auto occupancy = row_occupancy(tech, fp, controls, "owner", false);
  ASSERT_EQ(occupancy.rows.size(), 5);
  EXPECT_EQ(text(occupancy.rows[0].free), "0-10");
  EXPECT_EQ(text(occupancy.rows[1].free), "0-2 7-10");
  EXPECT_EQ(text(occupancy.rows[3].free), "0-2 7-10");
  EXPECT_EQ(text(occupancy.rows[4].free), "0-10");
}

TEST(RowOccupancy, CoveredAreaCountsOverlapsOnceAndStopsAtTheCore) {
  const ph::Rect core{0, 0, 1000, 1000};
  EXPECT_DOUBLE_EQ(covered_area({}, {}, core), 0);
  // two padded macros overlap by 100 x 300; the second reaches 100 past the core
  const std::vector<ph::Rect> macros{
      {600, 0,  800, 300},
      {700, 0, 1100, 300}
  };
  EXPECT_DOUBLE_EQ(covered_area({}, macros, core), 400 * 300);
  // a blockage half under a macro, and a soft one apart from it
  const std::vector<ph::Placement_blockage> blockages{
      {false, "m",   {{500, 0, 700, 300}}},
      { true,  "", {{0, 900, 1000, 1000}}}
  };
  EXPECT_DOUBLE_EQ(covered_area(blockages, macros, core), 500 * 300 + 1000 * 100);
}

TEST(RowOccupancy, ObstaclesTakeCapacityWhileFixedLogicAndBlockagesTakeSites) {
  const auto tech = technology();
  ph::Floorplan fp;
  fp.dbu = 100;
  fp.die = {0, 0, 1000, 300};
  for (int y = 0; y < 3; ++y) {
    fp.rows.push_back({"r" + std::to_string(y), "site", 0, y * 100, 10, 100, ph::Orientation::N});
  }
  fp.components = {component("m", "BLOCK", ph::Status::FIXED), component("f", "CORE", ph::Status::FIXED), component("p", "CORE", ph::Status::PLACED)};
  fp.components[1].place.x = 700;
  fp.blockages.push_back({false, "", {{0, 0, 200, 100}}});
  Occupancy_controls controls;
  controls.bins_x = controls.bins_y = 1;
  double seen = 0;
  const auto occupancy = row_occupancy(tech, fp, controls, "owner", true, [&](size_t bin, size_t row, double area) {
    EXPECT_EQ(bin, 0U);
    EXPECT_LT(row, 3U);
    seen += area;
  });
  EXPECT_EQ(occupancy.roles, (std::vector{Frame_role::obstacle, Frame_role::fixed_logic, Frame_role::movable}));
  EXPECT_DOUBLE_EQ(occupancy.grid.bins[0].capacity, 300000 - 40000);  // the macro only
  EXPECT_DOUBLE_EQ(seen, occupancy.grid.bins[0].capacity);
  EXPECT_DOUBLE_EQ(occupancy.grid.bins[0].after, 40000);  // the fixed logic cell
  EXPECT_EQ(text(occupancy.rows[0].free), "2-10");        // the hard blockage
  EXPECT_EQ(text(occupancy.rows[1].free), "0-3 5-6");     // macro, then the padded fixed cell
  EXPECT_EQ(text(occupancy.rows[2].free), "0-3 5-6");
  EXPECT_EQ(text(row_occupancy(tech, fp, controls, "owner", false).rows[0].free), "0-10");
}
}  // namespace livehd::placement
