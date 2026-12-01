// This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#include <set>
#include <sstream>

#include "gtest/gtest.h"
#include "legroute_internal.hpp"

namespace livehd::placement::lr {
namespace {
// One gcell row of six 100 x 100 gcells: M1 (the escape layer, horizontal), M2 (vertical), M3 (horizontal). M1 and M3
// have three tracks in the row (y 30, 50, 70).
struct Panel_frame {
  physical::Technology tech;
  physical::Floorplan  fp;
  Legroute_options     opt;
  Grid                 g;
  Panel_frame() {
    g.cols   = 6;
    g.rows   = 1;
    g.tile_w = g.tile_h = 100;
    g.die               = {0, 0, 600, 100};
    g.escape_layer      = "M1";
    g.layers            = {
        {"M1",  true, 20, 10, 2},
        {"M2", false, 20, 10, 2},
        {"M3",  true, 20, 10, 2}
    };
    g.obstacles.assign(3, {});
  }
  std::vector<std::vector<int>> cap(int tracks = 99) const {
    return std::vector<std::vector<int>>(3, std::vector<int>(g.size(), tracks));
  }
  // a horizontal run from gcell c0 to c1 as tile edges
  static std::vector<std::pair<int, int>> run(int c0, int c1) {
    std::vector<std::pair<int, int>> e;
    for (int c = c0; c < c1; ++c) {
      e.emplace_back(c, c + 1);
    }
    return e;
  }
  Legroute_plan_report::Panel assign(const std::vector<std::vector<std::pair<int, int>>>&    trees,
                                     std::vector<std::vector<gcell::Hints::Net::Panel_run>>& runs,
                                     const std::vector<std::vector<int>>&                    c) {
    Design                                               d{tech, fp, opt};
    std::vector<const std::vector<std::pair<int, int>>*> ptr;
    for (const auto& t : trees) {
      ptr.push_back(&t);
    }
    Legroute_plan_report::Panel out;
    panel_assign(d, g, c, ptr, out, &runs);
    return out;
  }
};

TEST(LegroutePanel, LongRunsTakeTheTrunkLayerAndTheRestIsCountedOver) {
  Panel_frame                                            f;
  std::vector<std::vector<gcell::Hints::Net::Panel_run>> runs;
  // four long runs across the row and one short hop: M3 holds three long runs, the escape layer only short ones
  const auto out = f.assign({f.run(0, 5), f.run(0, 5), f.run(0, 5), f.run(0, 5), f.run(0, 1)}, runs, f.cap());
  EXPECT_EQ(out.runs, 5u);
  EXPECT_EQ(out.long_runs, 4u);
  EXPECT_EQ(out.unassigned, 1u);
  EXPECT_EQ(out.long_unassigned, 1u);
  EXPECT_EQ(out.long_excess, 5u);  // five borders crossed by four long runs against three M3 tracks
  std::set<int64_t> m3;
  for (int n = 0; n < 4; ++n) {
    ASSERT_EQ(runs[size_t(n)].size(), 1u);
    EXPECT_EQ(runs[size_t(n)][0].layer, 2);
    EXPECT_EQ(runs[size_t(n)][0].lo, 0);
    EXPECT_EQ(runs[size_t(n)][0].hi, 5);
    if (!runs[size_t(n)][0].over) {
      m3.insert(runs[size_t(n)][0].coord);
    }
  }
  EXPECT_EQ(m3.size(), 3u);  // three distinct tracks; the fourth run shares one, marked over
  ASSERT_EQ(runs[4].size(), 1u);
  EXPECT_EQ(runs[4][0].layer, 0);  // the short hop on the escape layer
  EXPECT_FALSE(runs[4][0].over);
  // the same runs with every run allowed on the escape layer all fit
  f.opt.panel_low_hops = 10;
  EXPECT_EQ(f.assign({f.run(0, 5), f.run(0, 5), f.run(0, 5), f.run(0, 5), f.run(0, 1)}, runs, f.cap()).unassigned, 0u);
}

TEST(LegroutePanel, RunsThatMeetInAGcellShareATrackUnlessInclusive) {
  Panel_frame f;
  f.opt.panel_low_hops = 1;
  std::vector<std::vector<gcell::Hints::Net::Panel_run>> runs;
  // one M3 track: two runs that meet in gcell 2 fit on it one after the other
  auto                                                   cap = f.cap();
  cap[2]                                                     = std::vector<int>(f.g.size(), 1);
  EXPECT_EQ(f.assign({f.run(0, 2), f.run(2, 5)}, runs, cap).unassigned, 0u);
  EXPECT_EQ(runs[0][0].coord, runs[1][0].coord);
  // inclusive: both occupy gcell 2
  f.opt.panel_inclusive = true;
  EXPECT_EQ(f.assign({f.run(0, 2), f.run(2, 5)}, runs, cap).unassigned, 1u);
}

TEST(LegroutePanel, AnObstacleOnATrackKeepsLongRunsOffIt) {
  Panel_frame f;
  // a power strap over M3 track y = 50 in gcell 3
  f.g.obstacles[2].push_back({300, 45, 400, 55});
  std::vector<std::vector<gcell::Hints::Net::Panel_run>> runs;
  const auto                                             out = f.assign({f.run(0, 5), f.run(0, 5), f.run(0, 5)}, runs, f.cap());
  EXPECT_EQ(out.unassigned, 1u);
  for (const auto& r : runs) {
    if (!r[0].over) {
      EXPECT_NE(r[0].coord, 50);
    }
  }
}

TEST(LegroutePanel, HintsCarryThePanelRuns) {
  gcell::Hints h;
  h.cols = h.rows = 2;
  h.tile_w = h.tile_h = 10;
  h.panel_layers      = {"met1", "met2", "met3"};
  auto& n             = h.nets["a"];
  n.pins              = 2;
  n.panel.push_back({2, true, false, 1, 0, 1, 1234});
  n.panel.push_back({1, false, true, 0, 0, 1, 99});
  std::stringstream s;
  gcell::write_hints(h, s);
  const auto back = gcell::read_hints(s);
  EXPECT_EQ(back.panel_layers, h.panel_layers);
  const auto& m = back.nets.at("a").panel;
  ASSERT_EQ(m.size(), 2u);
  EXPECT_EQ(m[0].layer, 2);
  EXPECT_TRUE(m[0].horizontal);
  EXPECT_EQ(m[0].band, 1);
  EXPECT_EQ(m[0].coord, 1234);
  EXPECT_FALSE(m[1].horizontal);
  EXPECT_TRUE(m[1].over);
  // a file without a panel reads as before
  gcell::Hints plain = h;
  plain.panel_layers.clear();
  std::stringstream s2;
  gcell::write_hints(plain, s2);
  EXPECT_TRUE(gcell::read_hints(s2).nets.at("a").panel.empty());
}
}  // namespace
}  // namespace livehd::placement::lr
